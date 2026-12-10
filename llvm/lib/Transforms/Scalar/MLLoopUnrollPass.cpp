//===- MLLoopUnrollPass.cpp - ML-driven loop unroller --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass replaces LoopUnrollPass's cost-model-driven profitability
// decision with one learned instead: a single model, over the source loop's
// IR2Vec embedding, picks which of a fixed candidate factor set to unroll
// by -- including factor 1, "don't unroll", which is a real class, not a
// sentinel. A source loop whose chosen factor is 1 is left exactly as found;
// every other loop is unrolled by the model's chosen factor. See
// llvm/docs/MLGO.rst for setup.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/MLLoopUnrollPass.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/IR2Vec.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Scalar/LoopFeaturePrinter.h"
#include "llvm/Transforms/Scalar/LoopSampleBuilder.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Transforms/Utils/UnrollLoop.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#ifdef LLVM_HAVE_ONNXRUNTIME
#include "onnxruntime_c_api.h"
#endif

using namespace llvm;

#define DEBUG_TYPE "ml-loop-unroll"

static cl::opt<std::string> MLLoopUnrollModelPath(
    "ml-loop-unroll-model-path", cl::Optional,
    cl::desc("Path to the .onnx model (7-way classification over "
             "{1,2,4,8,16,32,64}, over mean(scalar fragment, live-in sum, "
             "combined IR2Vec vector) -- see meanEmbedding() -- optionally "
             "concatenated with its restricted static-feature vector, see "
             "-ml-loop-unroll-static-features) MLLoopUnrollPass consults "
             "for every source loop. Required for MLLoopUnrollPass to do "
             "anything; if unset, the pass warns and leaves every function "
             "unchanged."));

static cl::opt<bool> MLLoopUnrollStaticFeatures(
    "ml-loop-unroll-static-features", cl::init(false), cl::Hidden,
    cl::desc("Concatenate each source loop's restricted static-feature "
             "vector (arithmetic-intensity + trip-count/SCEV features, "
             "StaticFeatureNames -- see LoopFeaturePrinter.h's "
             "computeFeatures) onto its mean-pooled embedding before "
             "querying the model, matching a model trained on hedatu's "
             "CombinedMeanRestrictedStaticDataset (91-d: 75-d mean-pooled "
             "embedding + 16 restricted static features). Off by default: "
             "a plain-embedding model (hedatu's ScalarLiveVectorMeanDataset "
             "and its RankNet/MultiRegression/ListNet/Regression flavors) "
             "expects the bare 75-d mean-pooled embedding alone. Must match "
             "whichever dataset -ml-loop-unroll-model-path's model was "
             "trained/exported on -- see its manifest.json's "
             "\"static_feature_names\" (present only for the combined "
             "export)."));

static cl::opt<bool> MLLoopUnrollDropTripCountFeatures(
    "ml-loop-unroll-drop-tripcount-features", cl::init(false), cl::Hidden,
    cl::desc("Only meaningful alongside -ml-loop-unroll-static-features. "
             "Appends StaticFeatureNamesNoTripCount (the first 9 of "
             "StaticFeatureNames -- arithmetic-intensity only) instead of "
             "the full 16, dropping the trip-count/SCEV family "
             "(trip_count, trip_count_known, trip_count_max, "
             "trip_multiple, backedge_computable, estimated_trip_count, "
             "parent_trip_count) entirely rather than feeding the model a "
             "value it was never trained to see at this position. Those 7 "
             "features only resolve to a real value when ScalarEvolution "
             "can prove a loop's trip count is a compile-time constant; "
             "on benchmarks that bound their loops with runtime-set, "
             "non-const globals (e.g. Livermore Loops) they collapse to "
             "the same value for every loop, which the plain 16-wide path "
             "cannot avoid feeding the model regardless of what it was "
             "trained on. Must match whichever dataset "
             "-ml-loop-unroll-model-path's model was trained/exported on "
             "-- see its manifest.json's \"static_feature_names\" (9 "
             "entries, not 16, for a model exported with this flag's "
             "effect in mind)."));

static cl::opt<std::string> MLLoopUnrollOODReferencePath(
    "ml-loop-unroll-ood-reference-path", cl::Optional, cl::Hidden,
    cl::desc("Path to a raw float32 (N x D, row-major) training-distribution "
             "reference set -- hedatu's export_production.write_ood_files "
             "output (manifest.json's \"ood_reference_file\"). When this, "
             "-ml-loop-unroll-ood-params-path and "
             "-ml-loop-unroll-ood-reference-count are all set, a source "
             "loop whose query vector lands farther from every reference "
             "point than the reference set's own threshold is left "
             "untouched (as if the model had chosen factor 1), regardless "
             "of what the model actually outputs -- DL.md Section 3.10's "
             "fix for the model being *more* confident, not less, on loops "
             "unlike anything in training. Off by default (empty path "
             "disables the check entirely)."));

static cl::opt<std::string> MLLoopUnrollOODParamsPath(
    "ml-loop-unroll-ood-params-path", cl::Optional, cl::Hidden,
    cl::desc("Path to the raw float32 [threshold] ++ mean ++ std ++ "
             "log1p_mask file (manifest.json's \"ood_params_file\"), each "
             "D-wide except threshold, pairing with "
             "-ml-loop-unroll-ood-reference-path. Replicates the same "
             "log1p+z-score transform baked into model.onnx (export_onnx's "
             "_NormalizedMLP) so a raw query vector can be mapped into the "
             "reference set's normalized space before measuring distance."));

static cl::opt<unsigned> MLLoopUnrollOODReferenceCount(
    "ml-loop-unroll-ood-reference-count", cl::init(0), cl::Hidden,
    cl::desc("Number of rows (N) in -ml-loop-unroll-ood-reference-path's "
             "file -- manifest.json's \"ood_reference_count\". 0 (default) "
             "disables the OOD check."));

static cl::opt<float> MLLoopUnrollMinPredictedSpeedup(
    "ml-loop-unroll-min-predicted-speedup", cl::init(0.0f), cl::Hidden,
    cl::desc("Only meaningful when -ml-loop-unroll-model-path points at a "
             "regression export (multi_regression_*, \"logits\" = predicted "
             "speedup_vs_default per factor, NOT a classification/ranknet "
             "score) -- plain argmax over a regression model always names "
             "SOME factor even when every one of them is predicted worse "
             "than doing nothing, which is a real, measured failure mode on "
             "Livermore (kernel 24 regressed 46% from exactly this). When "
             "set > 0, the argmax factor is only applied if its OWN "
             "predicted speedup exceeds this value; otherwise the loop is "
             "left as-is, same as a model-chosen factor 1. Default 0.0 "
             "disables the gate (plain argmax, every predicted speedup is "
             "practically positive) -- matches hedatu's own "
             "LUF_EQUIVALENCE_REL_MARGIN convention at 1.02."));

static cl::opt<std::string> MLLoopUnrollDumpInputsPath(
    "ml-loop-unroll-dump-inputs-path", cl::Optional, cl::Hidden,
    cl::desc("One-off diagnostic: if set, appends one CSV line per source "
             "loop -- \"<HedatuID>,<line>,<raw ModelInput floats>\" (the "
             "SAME pre-normalization vector OODReferenceSet::nearestDistance "
             "normalizes internally) -- to this file, for offline analysis "
             "of why a query vector is/isn't flagged out-of-distribution. "
             "Off (empty path) by default; not meant to stay wired into any "
             "real build."));

static constexpr std::array<unsigned, 7> CandidateFactors = {1,  2,  4, 8,
                                                              16, 32, 64};

// Static-feature column order appended after the IR2Vec embedding when
// -ml-loop-unroll-static-features is set. MUST match hedatu's
// hedatu.dl.datasets.fragment_ablation_dataset.RESTRICTED_FEATURE_NAMES
// exactly (arithmetic-intensity features, then trip-count/SCEV features) --
// hedatu.dl.export_production.write_manifest records this same list, in
// this same order, in the model's manifest.json's "static_feature_names"
// for cross-checking. Kept in sync by hand across the language boundary,
// same as CandidateFactors above.
// NOTE: this array shrank from 53 to 16 (and the embedding half changed
// from the bare combined IR2Vec vector to mean(scalar fragment, live-in
// sum, combined vector), see meanEmbedding() below) when MLLoopUnrollPass
// was repointed at hedatu's ablation-study winner,
// CombinedMeanRestrictedStaticDataset -- any model checkpoint trained
// against the old 300/75 + 53 layout must be retrained before use; ONNX
// Runtime will reject a shape mismatch at Run() rather than silently
// misreading it.
static constexpr std::array<StringRef, 16> StaticFeatureNames = {
    "fp_ops",                 "int_ops",                "bytes_loaded",
    "bytes_stored",           "num_invariant_accesses", "num_unit_stride_accesses",
    "num_strided_accesses",   "num_irregular_accesses", "bytes_streamed",
    "trip_count",             "trip_count_known",       "trip_count_max",
    "trip_multiple",          "backedge_computable",    "estimated_trip_count",
    "parent_trip_count",
};

// The arithmetic-intensity-only prefix of StaticFeatureNames (its first 9
// entries), used in place of the full 16 when
// -ml-loop-unroll-drop-tripcount-features is set. MUST match hedatu's
// hedatu.dl.datasets.fragment_ablation_dataset.NO_TRIPCOUNT_FEATURE_NAMES
// exactly, same hand-synced-constant rule as StaticFeatureNames itself.
static constexpr std::array<StringRef, 9> StaticFeatureNamesNoTripCount = {
    "fp_ops",                 "int_ops",                "bytes_loaded",
    "bytes_stored",           "num_invariant_accesses", "num_unit_stride_accesses",
    "num_strided_accesses",   "num_irregular_accesses", "bytes_streamed",
};

/// The static-feature name list actually in effect for this invocation --
/// StaticFeatureNamesNoTripCount under
/// -ml-loop-unroll-drop-tripcount-features, StaticFeatureNames otherwise.
static ArrayRef<StringRef> activeStaticFeatureNames() {
  if (MLLoopUnrollDropTripCountFeatures)
    return StaticFeatureNamesNoTripCount;
  return StaticFeatureNames;
}

// Feature keys aggregated by MAX (not sum) when a source loop group spans
// several IR loops (a fused nest, or a vectorized body + its scalar
// remainder) -- mirrors hedatu's ir_extractor._aggregate_features /
// _FEATURE_MAX_KEYS exactly; every other key is a count and sums, same as
// meanEmbedding()'s Combined vector sums every present fragment's BodySum.
static const StringSet<> &staticFeatureMaxKeys() {
  static const StringSet<> Keys = {
      "trip_count",           "trip_count_known",     "trip_count_max",
      "trip_multiple",        "backedge_computable",  "estimated_trip_count",
      "parent_trip_count",    "loop_depth",           "num_blocks_in_lp",
      "is_rotated_form",      "is_loop_simplify_form", "has_dedicated_exits",
      "num_sibling_loops",    "in_optsize_function",  "has_unroll_enable",
      "has_unroll_disable",   "explicit_unroll_count", "has_vectorize_enable",
      "is_already_vectorized", "max_result_uses",
  };
  return Keys;
}

/// Computes one source loop's aggregated static-feature vector, in \p
/// Names order (activeStaticFeatureNames() -- StaticFeatureNames, or its
/// StaticFeatureNamesNoTripCount prefix under
/// -ml-loop-unroll-drop-tripcount-features): \p LS's present fragments'
/// already-computed Features (hedatu::buildLoopSamples calls
/// computeFeatures() once per fragment while building LS, so this never
/// recomputes it), merged exactly like hedatu's
/// ir_extractor._aggregate_features / dump.merge_feature_dicts (summed,
/// except staticFeatureMaxKeys(), which take the max across the group).
static SmallVector<float, 16>
aggregateStaticFeatures(const hedatu::LoopSample &LS,
                         ArrayRef<StringRef> Names) {
  DenseMap<StringRef, double> Merged;
  const StringSet<> &MaxKeys = staticFeatureMaxKeys();
  for (const std::optional<hedatu::FragmentSample> &Frag : LS.Fragments) {
    if (!Frag)
      continue;
    for (auto &[Name, Value] : Frag->Features) {
      auto It = Merged.find(Name);
      if (It == Merged.end())
        Merged[Name] = Value;
      else if (MaxKeys.contains(Name))
        It->second = std::max(It->second, Value);
      else
        It->second += Value;
    }
  }
  SmallVector<float, 16> Out(Names.size());
  for (unsigned I = 0, N = Names.size(); I != N; ++I)
    Out[I] = static_cast<float>(Merged.lookup(Names[I]));
  return Out;
}

/// Builds the embedding half of the model's input: mean(scalar fragment,
/// live-in sum, combined vector) -- the exact construction hedatu's
/// ablation-study winner, CombinedMeanRestrictedStaticDataset, trains on
/// (hedatu.dl.datasets.fragment_ablation_dataset). "combined vector" sums
/// every present fragment's BodySum (scalar plus any vectorized
/// fragments), matching training's families.ir2vec.vector; a missing
/// scalar fragment (a loop fully consumed by vectorization, with no
/// remainder) contributes zero, same as the Python side's zero-fill
/// convention for an absent fragment.
static ir2vec::Embedding meanEmbedding(const hedatu::LoopSample &LS,
                                       unsigned Dim) {
  ir2vec::Embedding Combined(Dim, 0.0);
  for (const std::optional<hedatu::FragmentSample> &Frag : LS.Fragments)
    if (Frag)
      Combined += Frag->BodySum;

  ir2vec::Embedding Scalar(Dim, 0.0);
  if (const std::optional<hedatu::FragmentSample> &Frag =
          LS.fragment(hedatu::FragmentRole::Scalar))
    Scalar = Frag->BodySum;

  const ir2vec::Embedding &LiveIn = LS.LiveInSum;
  ir2vec::Embedding Sum = Scalar + (LiveIn.empty() ? ir2vec::Embedding(Dim, 0.0)
                                                   : LiveIn) +
                         Combined;
  return Sum * (1.0 / 3.0);
}

namespace {

/// Tells a loop's query vector apart from anything resembling the training
/// distribution, so the model's decision can be distrusted there instead of
/// trusted at face value -- DL.md Section 3.10 found the model's confidence
/// goes the *wrong* direction (higher, not lower) the farther a loop sits
/// from its nearest training neighbor, so there is nothing in the model
/// itself that already does this. Disabled (isValid() == false) unless all
/// three -ml-loop-unroll-ood-* flags are set and both files parse at the
/// expected size for \p Dim (the exact width of the vector
/// MLLoopUnrollPass::run already builds per loop group -- IR2Vec embedding,
/// plus the static-feature vector when that's enabled).
class OODReferenceSet {
public:
  OODReferenceSet(LLVMContext &Ctx, unsigned Dim) : Dim(Dim) {
    if (MLLoopUnrollOODReferencePath.empty() ||
        MLLoopUnrollOODParamsPath.empty() ||
        MLLoopUnrollOODReferenceCount == 0)
      return;

    auto ParamsBuf = MemoryBuffer::getFile(MLLoopUnrollOODParamsPath);
    if (!ParamsBuf) {
      Ctx.emitError("MLLoopUnrollPass: cannot read OOD params file '" +
                    MLLoopUnrollOODParamsPath +
                    "': " + ParamsBuf.getError().message());
      return;
    }
    size_t ExpectedParamsFloats = 1 + 3 * static_cast<size_t>(Dim);
    if ((*ParamsBuf)->getBufferSize() != ExpectedParamsFloats * sizeof(float)) {
      Ctx.emitError("MLLoopUnrollPass: OOD params file '" +
                    MLLoopUnrollOODParamsPath +
                    "' has the wrong size for Dim=" + Twine(Dim));
      return;
    }
    const float *ParamsData =
        reinterpret_cast<const float *>((*ParamsBuf)->getBufferStart());
    Threshold = ParamsData[0];
    Mean.assign(ParamsData + 1, ParamsData + 1 + Dim);
    Std.assign(ParamsData + 1 + Dim, ParamsData + 1 + 2 * Dim);
    Log1pMask.assign(ParamsData + 1 + 2 * Dim, ParamsData + 1 + 3 * Dim);

    auto RefBuf = MemoryBuffer::getFile(MLLoopUnrollOODReferencePath);
    if (!RefBuf) {
      Ctx.emitError("MLLoopUnrollPass: cannot read OOD reference file '" +
                    MLLoopUnrollOODReferencePath +
                    "': " + RefBuf.getError().message());
      return;
    }
    size_t ExpectedRefFloats =
        static_cast<size_t>(MLLoopUnrollOODReferenceCount) * Dim;
    if ((*RefBuf)->getBufferSize() != ExpectedRefFloats * sizeof(float)) {
      Ctx.emitError("MLLoopUnrollPass: OOD reference file '" +
                    MLLoopUnrollOODReferencePath +
                    "' has the wrong size for N=" +
                    Twine(unsigned(MLLoopUnrollOODReferenceCount)) +
                    ", Dim=" + Twine(Dim));
      return;
    }
    const float *RefData =
        reinterpret_cast<const float *>((*RefBuf)->getBufferStart());
    Reference.assign(RefData, RefData + ExpectedRefFloats);
    Valid = true;
  }

  bool isValid() const { return Valid; }

  float threshold() const { return Threshold; }

  /// Normalizes \p RawQuery (log1p's the masked columns, then z-scores --
  /// the same transform _NormalizedMLP bakes into model.onnx) and returns
  /// its Euclidean distance to the nearest reference point.
  float nearestDistance(ArrayRef<float> RawQuery) const {
    SmallVector<float> Query(RawQuery.begin(), RawQuery.end());
    for (unsigned I = 0; I != Dim; ++I) {
      float V = Query[I];
      if (Log1pMask[I] != 0.0f)
        V = std::log1p(V);
      Query[I] = (V - Mean[I]) / Std[I];
    }
    float BestDistSq = std::numeric_limits<float>::max();
    for (unsigned R = 0, N = MLLoopUnrollOODReferenceCount; R != N; ++R) {
      const float *Row = &Reference[static_cast<size_t>(R) * Dim];
      float DistSq = 0.0f;
      for (unsigned I = 0; I != Dim; ++I) {
        float Diff = Query[I] - Row[I];
        DistSq += Diff * Diff;
      }
      BestDistSq = std::min(BestDistSq, DistSq);
    }
    return std::sqrt(BestDistSq);
  }

private:
  unsigned Dim;
  bool Valid = false;
  float Threshold = 0.0f;
  SmallVector<float> Mean, Std, Log1pMask, Reference;
};

} // namespace

// -- Model I/O contract ---------------------------------------------------//
// See hedatu's src/hedatu/dl/export_production.py (the exporter that writes
// the .onnx file this flag points at) and
// src/hedatu/dl/datasets/classification_dataset.py (UNROLL_FACTORS, the same
// ascending grid as CandidateFactors above, index-for-index) for the
// canonical copy of this contract. The two repos can't share a constant
// across the language boundary, so CandidateFactors above must be kept in
// sync with UNROLL_FACTORS by hand.
static constexpr const char *ModelInputName = "embedding";
static constexpr const char *ModelOutputName = "logits";

#ifdef LLVM_HAVE_ONNXRUNTIME
namespace {

/// True (status consumed) iff \p Status is null; otherwise emits an error
/// describing \p What and releases \p Status.
bool checkOrtStatus(LLVMContext &Ctx, const OrtApi *Api, OrtStatus *Status,
                    const Twine &What) {
  if (!Status)
    return true;
  Ctx.emitError(Twine("MLLoopUnrollPass: ONNX Runtime error while ") + What +
               ": " + Api->GetErrorMessage(Status));
  Api->ReleaseStatus(Status);
  return false;
}

/// Thin wrapper around an ONNX Runtime session evaluating a model with ONE
/// named float-tensor input (shape [1, N], N = the input vector's width) and
/// ONE named float-tensor output (shape [1, M], M read back from the
/// model's own output, not fixed here). Uses the ORT C API directly, rather
/// than the C++ wrapper (which reports errors via C++ exceptions), since
/// LLVM libraries are built without exception support.
class OnnxFloatSession {
public:
  /// \p Env is owned by the caller, which must keep it alive for as long as
  /// the session.
  OnnxFloatSession(LLVMContext &Ctx, const OrtApi *Api, OrtEnv *Env,
                   const std::string &ModelPath)
      : Ctx(Ctx), Api(Api) {
    OrtSessionOptions *Options = nullptr;
    if (!checkOrtStatus(Ctx, Api, Api->CreateSessionOptions(&Options),
                       "creating session options"))
      return;
    scope_exit OptionsGuard([&] { Api->ReleaseSessionOptions(Options); });

#ifdef _WIN32
    std::wstring WideModelPath(ModelPath.begin(), ModelPath.end());
    const ORTCHAR_T *PathArg = WideModelPath.c_str();
#else
    const ORTCHAR_T *PathArg = ModelPath.c_str();
#endif
    if (!checkOrtStatus(Ctx, Api,
                       Api->CreateSession(Env, PathArg, Options, &Session),
                       Twine("loading the ONNX model at '") + ModelPath + "'"))
      return;

    if (!checkOrtStatus(Ctx, Api,
                       Api->CreateCpuMemoryInfo(OrtArenaAllocator,
                                                OrtMemTypeDefault, &MemoryInfo),
                       "creating CPU memory info"))
      return;
  }

  ~OnnxFloatSession() {
    if (MemoryInfo)
      Api->ReleaseMemoryInfo(MemoryInfo);
    if (Session)
      Api->ReleaseSession(Session);
  }

  OnnxFloatSession(const OnnxFloatSession &) = delete;
  OnnxFloatSession &operator=(const OnnxFloatSession &) = delete;

  bool isValid() const { return Session != nullptr; }

  /// Runs the session on one [1, Input.size()] float input tensor named
  /// \p InputName, returning the named output tensor's float data (however
  /// wide it is -- the caller checks the width it expected), or
  /// std::nullopt on failure (an error has already been emitted).
  std::optional<std::vector<float>> run(const char *InputName,
                                        ArrayRef<float> Input,
                                        const char *OutputName) {
    std::vector<float> InputData(Input.begin(), Input.end());
    std::array<int64_t, 2> Shape{1, static_cast<int64_t>(Input.size())};

    OrtValue *InputTensor = nullptr;
    if (!checkOrtStatus(Ctx, Api,
                       Api->CreateTensorWithDataAsOrtValue(
                           MemoryInfo, InputData.data(),
                           InputData.size() * sizeof(float), Shape.data(),
                           Shape.size(), ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
                           &InputTensor),
                       Twine("creating the '") + InputName + "' input tensor"))
      return std::nullopt;
    scope_exit InputGuard([&] { Api->ReleaseValue(InputTensor); });

    const char *InputNames[] = {InputName};
    const char *OutputNames[] = {OutputName};
    const OrtValue *Inputs[] = {InputTensor};

    OrtValue *OutputTensor = nullptr;
    if (!checkOrtStatus(Ctx, Api,
                       Api->Run(Session, /*run_options=*/nullptr, InputNames,
                               Inputs, 1, OutputNames, 1, &OutputTensor),
                       Twine("running the ONNX model (output '") +
                           OutputName + "')"))
      return std::nullopt;
    scope_exit OutputGuard([&] { Api->ReleaseValue(OutputTensor); });

    OrtTensorTypeAndShapeInfo *Info = nullptr;
    if (!checkOrtStatus(Ctx, Api,
                       Api->GetTensorTypeAndShape(OutputTensor, &Info),
                       "reading the output tensor shape"))
      return std::nullopt;
    scope_exit InfoGuard([&] { Api->ReleaseTensorTypeAndShapeInfo(Info); });

    size_t NumElements = 0;
    if (!checkOrtStatus(Ctx, Api,
                       Api->GetTensorShapeElementCount(Info, &NumElements),
                       "reading the output tensor element count"))
      return std::nullopt;

    float *OutData = nullptr;
    if (!checkOrtStatus(Ctx, Api,
                       Api->GetTensorMutableData(
                           OutputTensor, reinterpret_cast<void **>(&OutData)),
                       Twine("reading the '") + OutputName + "' output tensor"))
      return std::nullopt;

    return std::vector<float>(OutData, OutData + NumElements);
  }

private:
  LLVMContext &Ctx;
  const OrtApi *Api;
  OrtSession *Session = nullptr;
  OrtMemoryInfo *MemoryInfo = nullptr;
};

} // namespace
#endif // LLVM_HAVE_ONNXRUNTIME

PreservedAnalyses MLLoopUnrollPass::run(Function &F,
                                        FunctionAnalysisManager &AM) {
  auto &LI = AM.getResult<LoopAnalysis>(F);
  if (LI.empty())
    return PreservedAnalyses::all();

  const ir2vec::Vocabulary *Vocab =
      AM.getResult<ModuleAnalysisManagerFunctionProxy>(F)
          .getCachedResult<IR2VecVocabAnalysis>(*F.getParent());
  if (!Vocab || !Vocab->isValid()) {
    F.getContext().emitError(
        "MLLoopUnrollPass: IR2Vec vocabulary unavailable for '" +
        F.getName() +
        "' (was require<ir2vec-vocab> run first?); skipping function.");
    return PreservedAnalyses::all();
  }

#ifdef LLVM_HAVE_ONNXRUNTIME
  if (MLLoopUnrollModelPath.empty()) {
    F.getContext().emitError(
        "MLLoopUnrollPass: -ml-loop-unroll-model-path must be set; skipping "
        "function '" +
        F.getName() + "'.");
    return PreservedAnalyses::all();
  }

  auto &SE = AM.getResult<ScalarEvolutionAnalysis>(F);
  auto &TTI = AM.getResult<TargetIRAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  auto &AC = AM.getResult<AssumptionAnalysis>(F);
  auto &ORE = AM.getResult<OptimizationRemarkEmitterAnalysis>(F);

  auto Embedder =
      ir2vec::Embedder::create(ir2vec::IR2VecEmbeddingKind, F, *Vocab);
  if (!Embedder) {
    F.getContext().emitError(
        "MLLoopUnrollPass: failed to create IR2Vec embedder for '" +
        F.getName() + "'; skipping function.");
    return PreservedAnalyses::all();
  }

  unsigned Dim = Vocab->getDimension();

  // Build every *source loop's* fragments/live-ins/static features NOW --
  // before the per-loop simplifyLoop()/formLCSSA() canonicalization below
  // and before any UnrollLoop() mutates the function. This is the exact
  // same shared builder LoopSamplePrinterPass uses for training-data
  // extraction (hedatu::buildLoopSamples, LoopSampleBuilder.h), grouping by
  // (hedatu.loop.id, origin function, inlinedAt chain) rather than bare
  // source location, so the two can never drift apart; doing it up front
  // avoids ever feeding a mutated function back into the embedder, which
  // never has invalidateEmbeddings() called on it here. Requires
  // -stamp-loop-ids to be active for FragmentRole classification to be
  // meaningful (PassBuilderPipelines.cpp forces it on automatically
  // alongside -enable-ml-loop-unroll) -- without it every fragment defaults
  // to Scalar and a genuinely vectorized loop's main-vector/scalar
  // fragments collide (LoopSample::Ambiguous), silently degrading the
  // model's input instead of matching what it was trained on.
  SmallVector<hedatu::LoopSample, 0> Samples =
      hedatu::buildLoopSamples(LI, SE, Embedder.get(), Dim, TTI);

  // Same width as the ModelInput vector built per source loop below --
  // loaded fresh per function call, same as the ONNX session itself just
  // below; isValid() is false (and nearestDistance() is never called)
  // unless every -ml-loop-unroll-ood-* flag is set.
  unsigned InputWidth =
      Dim + (MLLoopUnrollStaticFeatures ? activeStaticFeatureNames().size() : 0);
  OODReferenceSet OOD(F.getContext(), InputWidth);

  const OrtApi *Api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
  if (!Api) {
    F.getContext().emitError(
        "MLLoopUnrollPass: failed to obtain the ONNX Runtime C API (version "
        "mismatch against the linked libonnxruntime)");
    return PreservedAnalyses::all();
  }

  OrtEnv *Env = nullptr;
  if (!checkOrtStatus(F.getContext(), Api,
                      Api->CreateEnv(ORT_LOGGING_LEVEL_WARNING,
                                     "ml-loop-unroll", &Env),
                      "creating the ONNX Runtime environment"))
    return PreservedAnalyses::all();
  scope_exit EnvGuard([&] { Api->ReleaseEnv(Env); });

  OnnxFloatSession ModelSession(F.getContext(), Api, Env,
                                MLLoopUnrollModelPath);
  if (!ModelSession.isValid())
    return PreservedAnalyses::all();

  // Confirms real activation (vocab + the ONNX model loaded), not just that
  // -enable-ml-loop-unroll was passed -- visible in build logs alongside the
  // -mllvm flags themselves. Goes to stderr, not stdout, so it can't
  // corrupt `-o -` / `-emit-llvm -o -` output.
  errs() << "MLLoopUnrollPass: activated for function '" << F.getName()
         << "' (model=" << MLLoopUnrollModelPath << ", vocab dim=" << Dim
         << ", ir2vec kind="
         << (ir2vec::IR2VecEmbeddingKind == IR2VecKind::FlowAware
                 ? "flow-aware"
                 : "symbolic")
         << ", static_features="
         << (MLLoopUnrollStaticFeatures ? "on" : "off")
         << (MLLoopUnrollStaticFeatures && MLLoopUnrollDropTripCountFeatures
                 ? " (tripcount-dropped)"
                 : "")
         << ", ood_check=" << (OOD.isValid() ? "on" : "off") << ")\n";

  bool Changed = false;
  for (hedatu::LoopSample &Sample : Samples) {
    // Argmax over the model's logits -- the same decision rule hedatu's
    // training formulation targets (classification_module.py's
    // _acceptable_set_loss is trained so argmax lands in the leaf's
    // acceptable factor set). meanEmbedding() is a double-backed Embedding;
    // ONNX Runtime expects float32. When -ml-loop-unroll-static-features is
    // on, the static-feature vector (same StaticFeatureNames order the
    // model was exported with) is appended after the embedding -- matching
    // hedatu's CombinedMeanRestrictedStaticDataset._raw_input, which
    // concatenates [mean-embedding, static] in that order.
    ir2vec::Embedding MeanVec = meanEmbedding(Sample, Dim);
    std::vector<float> ModelInput(MeanVec.begin(), MeanVec.end());
    if (MLLoopUnrollStaticFeatures) {
      auto StaticFeats = aggregateStaticFeatures(Sample, activeStaticFeatureNames());
      ModelInput.insert(ModelInput.end(), StaticFeats.begin(), StaticFeats.end());
    }

    // Every physical loop this source loop is made of, in a stable
    // (role-indexed) order -- the vector body, epilogue vector and scalar
    // remainder are all one decision's worth of loops to apply it to.
    SmallVector<Loop *, 3> SampleLoops;
    for (const std::optional<hedatu::FragmentSample> &Frag : Sample.Fragments)
      if (Frag)
        SampleLoops.push_back(Frag->L);
    Loop *AnchorLoop = SampleLoops.front();

    if (!MLLoopUnrollDumpInputsPath.empty()) {
      std::error_code EC;
      raw_fd_ostream DumpFile(MLLoopUnrollDumpInputsPath, EC,
                              sys::fs::OF_Append | sys::fs::OF_Text);
      if (!EC) {
        DebugLoc AnchorLoc = AnchorLoop->getStartLoc();
        DumpFile << Sample.Key.HedatuID << ","
                 << (AnchorLoc ? AnchorLoc.getLine() : 0);
        for (float V : ModelInput)
          DumpFile << "," << V;
        DumpFile << "\n";
      }
    }

    if (OOD.isValid()) {
      float Distance = OOD.nearestDistance(ModelInput);
      if (Distance > OOD.threshold()) {
        // Farther from every training leaf than training leaves typically
        // sit from each other -- DL.md 3.10 found the model gets MORE
        // confident, not less, exactly here, so its argmax is not trusted;
        // leave the loop exactly as found, same as a model-chosen factor 1.
        ORE.emit([&]() {
          return OptimizationRemark(DEBUG_TYPE, "MLUnrollOOD",
                                    AnchorLoop->getStartLoc(),
                                    AnchorLoop->getHeader())
                 << "loop is out-of-distribution (distance "
                 << ore::NV("Distance", Distance) << " > threshold "
                 << ore::NV("Threshold", OOD.threshold())
                 << "); leaving as-is instead of trusting the model";
        });
        LLVM_DEBUG(dbgs() << "MLLoopUnroll: source loop '"
                          << Sample.Key.HedatuID << "' flagged OOD (distance="
                          << Distance << " > threshold=" << OOD.threshold()
                          << "); leaving as-is\n");
        continue;
      }
    }

    std::optional<std::vector<float>> Logits =
        ModelSession.run(ModelInputName, ModelInput, ModelOutputName);
    if (!Logits || Logits->size() != CandidateFactors.size()) {
      // An error describing the failure has already been emitted by
      // OnnxFloatSession::run(); stop processing this function's remaining
      // loops rather than guessing.
      break;
    }
    unsigned FactorIdx = static_cast<unsigned>(std::distance(
        Logits->begin(), std::max_element(Logits->begin(), Logits->end())));
    unsigned ChosenFactor = CandidateFactors[FactorIdx];

    ORE.emit([&]() {
      auto R = OptimizationRemark(DEBUG_TYPE, "MLUnrollDecision",
                                  AnchorLoop->getStartLoc(),
                                  AnchorLoop->getHeader())
               << "model chose factor "
               << ore::NV("Factor", static_cast<int>(ChosenFactor));
      return R;
    });

    if (ChosenFactor == 1) {
      // Factor 1 is "don't unroll" -- a real class, not a sentinel. Leave
      // every IR loop in this source loop's group exactly as found.
      LLVM_DEBUG(dbgs() << "MLLoopUnroll: source loop '" << Sample.Key.HedatuID
                        << "' model chose factor 1; leaving as-is\n");
      continue;
    }

    if (MLLoopUnrollMinPredictedSpeedup > 0.0f &&
        (*Logits)[FactorIdx] < MLLoopUnrollMinPredictedSpeedup) {
      // The argmax factor's OWN predicted speedup doesn't clear the bar --
      // every candidate (this one included) is predicted not worth it, so
      // naming a "winner" at all would be the regression plain argmax hit
      // on Livermore kernel 24. Leave as-is, same as factor 1.
      ORE.emit([&]() {
        return OptimizationRemark(DEBUG_TYPE, "MLUnrollBelowMargin",
                                  AnchorLoop->getStartLoc(),
                                  AnchorLoop->getHeader())
               << "best factor " << ore::NV("Factor", static_cast<int>(ChosenFactor))
               << "'s predicted speedup " << ore::NV("Predicted", (*Logits)[FactorIdx])
               << " is below the " << ore::NV("Margin", MLLoopUnrollMinPredictedSpeedup.getValue())
               << " margin; leaving as-is instead of trusting the model";
      });
      LLVM_DEBUG(dbgs() << "MLLoopUnroll: source loop '" << Sample.Key.HedatuID
                        << "' best factor " << ChosenFactor << " predicted "
                        << (*Logits)[FactorIdx] << " < margin "
                        << MLLoopUnrollMinPredictedSpeedup.getValue()
                        << "; leaving as-is\n");
      continue;
    }
    LLVM_DEBUG(dbgs() << "MLLoopUnroll: source loop '" << Sample.Key.HedatuID
                      << "' model chose factor " << ChosenFactor << "\n");

    // Apply the source loop's decision to every IR loop it is made of (the
    // vector body and the scalar remainder are treated alike -- the
    // training label lumped their effect together, so this is the
    // consistent action).
    for (Loop *L : SampleLoops) {
      // Canonicalize this loop only -- scoped to loops we are actually about
      // to unroll, unlike LoopUnrollPass's whole-function upfront pass,
      // since we only ever consider innermost loops and unrolling one
      // cannot spawn new inner loops that would need separate worklist
      // handling. tryToUnrollLoop()/UnrollLoop() is a no-op on a loop that
      // isn't already in loop-simplify form.
      bool LocalChanged = simplifyLoop(L, &DT, &LI, &SE, &AC, nullptr,
                                       /*PreserveLCSSA=*/false);
      // LCSSA must hold for the whole nest, not just L: unrolling L can
      // invalidate a parent loop's LCSSA form, and UnrollLoop's own
      // PreserveLCSSA postcondition check asserts on the parent, not L.
      // LoopUnrollPass gets this for free by running under the
      // LoopPassManager; since this pass calls UnrollLoop directly, it has
      // to re-form LCSSA starting from the outermost loop in the nest.
      LocalChanged |=
          formLCSSARecursively(*L->getOutermostLoop(), DT, &LI, &SE);
      Changed |= LocalChanged;

      if (!L->getLoopPreheader() || !L->getLoopLatch())
        continue;

      // Reuse the same TTI-informed preference gathering LoopUnrollPass
      // itself uses, purely for the fields the model does not decide
      // (expansion budget, remainder handling, etc.); Count/Force are
      // overridden below since the model has already made the profitability
      // call.
      TargetTransformInfo::UnrollingPreferences UP = gatherUnrollingPreferences(
          L, SE, TTI, /*BFI=*/nullptr, /*PSI=*/nullptr, ORE, /*OptLevel=*/2,
          /*UserThreshold=*/std::nullopt, /*UserCount=*/ChosenFactor,
          /*UserAllowPartial=*/true, /*UserRuntime=*/true,
          /*UserUpperBound=*/std::nullopt,
          /*UserFullUnrollMaxCount=*/std::nullopt);

      UnrollLoopOptions ULO;
      ULO.Count = ChosenFactor;
      ULO.Force = true;
      ULO.Runtime = true;
      ULO.AllowExpensiveTripCount = UP.AllowExpensiveTripCount;
      ULO.UnrollRemainder = UP.UnrollRemainder;
      ULO.ForgetAllSCEV = false;
      ULO.SCEVExpansionBudget = UP.SCEVExpansionBudget;
      ULO.RuntimeUnrollMultiExit = UP.RuntimeUnrollMultiExit;
      ULO.AddAdditionalAccumulators = UP.AddAdditionalAccumulators;

      LoopUnrollResult Result = UnrollLoop(L, ULO, &LI, &SE, &DT, &AC, &TTI,
                                           &ORE, /*PreserveLCSSA=*/true);
      Changed |= Result != LoopUnrollResult::Unmodified;
    }
  }

  if (!Changed)
    return PreservedAnalyses::all();
  return getLoopPassPreservedAnalyses();
#else
  F.getContext().emitError(
      "MLLoopUnrollPass requires LLVM built with LLVM_HAVE_ONNXRUNTIME "
      "(see llvm/docs/MLGO.rst); skipping.");
  return PreservedAnalyses::all();
#endif
}
