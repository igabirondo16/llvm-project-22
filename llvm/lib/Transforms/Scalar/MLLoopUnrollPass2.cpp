//===- MLLoopUnrollPass2.cpp - two-stage ML-driven loop unroller ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A two-stage alternative to MLLoopUnrollPass's single 7-way model: a binary
// gate decides whether unrolling a source loop at all beats the compiler's
// own default heuristic, and only when it says yes does a 7-way picker
// choose which factor to unroll by. Whenever this pass does NOT apply a real
// ML-chosen factor -- the gate says NOT_WINNER, or the gate says WINNER but
// the picker's own argmax is factor 1 (a real "don't bother" class, not a
// sentinel) -- it falls back to LoopUnrollPass's own cost-model heuristic
// via tryToUnrollLoop() (the exact per-loop entry point LoopUnrollPass::run()
// itself uses), rather than leaving the loop untouched. See
// llvm/docs/MLGO.rst for setup.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/MLLoopUnrollPass2.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/IR2Vec.h"
#include "llvm/Analysis/LoopAccessAnalysis.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/ProfileSummaryInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Scalar/LoopFeaturePrinter.h"
#include "llvm/Transforms/Scalar/LoopSampleBuilder.h"
#include "llvm/Transforms/Scalar/LoopUnrollPass.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Transforms/Utils/UnrollLoop.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <vector>

#ifdef LLVM_HAVE_ONNXRUNTIME
#include "onnxruntime_c_api.h"
#endif

using namespace llvm;

#define DEBUG_TYPE "ml-loop-unroll2"

static cl::opt<std::string> MLLoopUnroll2GateModelPath(
    "ml-loop-unroll2-gate-model-path", cl::Optional,
    cl::desc("Path to the gate's .onnx model: binary WINNER/NOT_WINNER "
             "classifier, one input named \"embedding\" (width set by "
             "-ml-loop-unroll2-gate-feature-kind) and one output named "
             "\"probabilities\" ([1, 2] float, column 1 = P(WINNER)). "
             "Required for this pass to do anything."));

static cl::opt<std::string> MLLoopUnroll2PickerModelPath(
    "ml-loop-unroll2-picker-model-path", cl::Optional,
    cl::desc("Path to the picker's .onnx model: 7-way classifier over "
             "{1,2,4,8,16,32,64}, one input named \"embedding\" (the full "
             "mean-pooled-IR2Vec + restricted-static-feature vector, same "
             "layout as MLLoopUnrollPass's combined input) and one output "
             "named \"logits\" ([1, 7] float). Only ever consulted for a "
             "source loop the gate calls WINNER. Required for this pass to "
             "do anything."));

static cl::opt<std::string> MLLoopUnroll2GateFeatureKind(
    "ml-loop-unroll2-gate-feature-kind", cl::init("combined"), cl::Hidden,
    cl::desc("Which slice of the shared (embedding ++ static) vector the "
             "gate model was trained/exported on: \"combined\" (the whole "
             "vector, unchanged), \"ir2vec\" (the leading mean-pooled "
             "embedding alone), or \"static\" (the trailing restricted "
             "static-feature vector alone). Must match the gate's own "
             "export -- see its manifest.json's \"gate_feature_kind\"."));

static cl::opt<float> MLLoopUnroll2Threshold(
    "ml-loop-unroll2-threshold", cl::init(0.5f), cl::Hidden,
    cl::desc("Gate proceed threshold on P(WINNER): the picker is consulted "
             "iff P(WINNER) >= this value; otherwise this source loop falls "
             "back to the default heuristic. 0.5 is the plain argmax point "
             "of a 2-class softmax."));

static cl::opt<std::string> MLLoopUnroll2StaticFeatureNames(
    "ml-loop-unroll2-static-feature-names", cl::init(""), cl::Hidden,
    cl::desc("Comma-separated static-feature columns appended after the "
             "IR2Vec embedding, in order -- the export manifest.json's "
             "\"static_feature_names\". Each name is read from the hot "
             "fragment's unroll features (main vector body, else scalar, "
             "else epilogue -- hedatu's HOT_ROLE_ORDER), else from the "
             "merged static features. Setting it also computes the unroll "
             "features. Empty: the legacy 16 restricted features."));

static cl::opt<bool> MLLoopUnroll2Factor1NoUnroll(
    "ml-loop-unroll2-factor1-no-unroll", cl::init(false), cl::Hidden,
    cl::desc("When the gate proceeds and the picker chooses factor 1, leave "
             "the loop un-unrolled (training's meaning of factor 1, a forced "
             "unroll_count(1)) instead of falling back to the default "
             "heuristic."));

static constexpr std::array<unsigned, 7> CandidateFactors = {1,  2,  4, 8,
                                                              16, 32, 64};

// Static-feature column order appended after the IR2Vec embedding. MUST
// match hedatu's hedatu.dl.datasets.fragment_ablation_dataset.
// RESTRICTED_FEATURE_NAMES exactly -- same hand-synced-constant rule as
// MLLoopUnrollPass.cpp's own StaticFeatureNames, which this is a verbatim
// copy of (kept duplicated rather than shared, since the two passes are
// each self-contained translation units with no shared header between
// them today).
static constexpr std::array<StringRef, 16> StaticFeatureNames = {
    "fp_ops",                 "int_ops",                "bytes_loaded",
    "bytes_stored",           "num_invariant_accesses", "num_unit_stride_accesses",
    "num_strided_accesses",   "num_irregular_accesses", "bytes_streamed",
    "trip_count",             "trip_count_known",       "trip_count_max",
    "trip_multiple",          "backedge_computable",    "estimated_trip_count",
    "parent_trip_count",
};

// Feature keys aggregated by MAX (not sum) when a source loop group spans
// several IR loops -- verbatim copy of MLLoopUnrollPass.cpp's own
// staticFeatureMaxKeys(), see that file for the full rationale.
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

/// Computes one source loop's aggregated static-feature vector, in
/// StaticFeatureNames order. Verbatim copy of MLLoopUnrollPass.cpp's own
/// aggregateStaticFeatures (see that file for the full rationale).
static DenseMap<StringRef, double>
mergeStaticFeatures(const hedatu::LoopSample &LS) {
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
  return Merged;
}

static SmallVector<float, 16>
aggregateStaticFeatures(const hedatu::LoopSample &LS) {
  DenseMap<StringRef, double> Merged = mergeStaticFeatures(LS);
  SmallVector<float, 16> Out(StaticFeatureNames.size());
  for (unsigned I = 0, N = StaticFeatureNames.size(); I != N; ++I)
    Out[I] = static_cast<float>(Merged.lookup(StaticFeatureNames[I]));
  return Out;
}

/// Builds the static columns named by -ml-loop-unroll2-static-feature-names:
/// each from the hot fragment's unroll features (hedatu's
/// unroll_family_features: main vector body, else scalar, else epilogue),
/// else from the merged static features. Returns std::nullopt and sets
/// \p Missing to the first name found in neither.
static std::optional<SmallVector<float, 32>>
namedStaticFeatures(const hedatu::LoopSample &LS, ArrayRef<StringRef> Names,
                    StringRef &Missing) {
  const FeatureRow *Hot = nullptr;
  for (hedatu::FragmentRole Role :
       {hedatu::FragmentRole::MainVector, hedatu::FragmentRole::Scalar,
        hedatu::FragmentRole::EpilogueVector}) {
    const std::optional<hedatu::FragmentSample> &Frag = LS.fragment(Role);
    if (Frag && !Frag->UnrollFeatures.empty()) {
      Hot = &Frag->UnrollFeatures;
      break;
    }
  }
  DenseMap<StringRef, double> Merged = mergeStaticFeatures(LS);
  SmallVector<float, 32> Out;
  for (StringRef Name : Names) {
    std::optional<double> Value;
    if (Hot)
      for (const auto &[Key, V] : *Hot)
        if (Key == Name) {
          Value = V;
          break;
        }
    if (!Value) {
      auto It = Merged.find(Name);
      if (It == Merged.end()) {
        Missing = Name;
        return std::nullopt;
      }
      Value = It->second;
    }
    Out.push_back(static_cast<float>(*Value));
  }
  return Out;
}

/// Builds mean(scalar fragment, live-in sum, combined vector) -- verbatim
/// copy of MLLoopUnrollPass.cpp's own meanEmbedding (see that file for the
/// full rationale).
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

/// Slices the full (embedding ++ static) vector down to whichever subset
/// -ml-loop-unroll2-gate-feature-kind names, mirroring hedatu's own
/// gate_picker.gate.select_gate_feature_kind exactly.
static std::vector<float> selectGateFeatures(ArrayRef<float> Full,
                                              unsigned EmbeddingDim) {
  if (MLLoopUnroll2GateFeatureKind == "ir2vec")
    return std::vector<float>(Full.begin(), Full.begin() + EmbeddingDim);
  if (MLLoopUnroll2GateFeatureKind == "static")
    return std::vector<float>(Full.begin() + EmbeddingDim, Full.end());
  return std::vector<float>(Full.begin(), Full.end());
}

// -- Model I/O contract ---------------------------------------------------//
// See hedatu's scripts/export_gate_picker.py (the exporter that writes the
// two .onnx files these flags point at) for the canonical copy of this
// contract. The two repos can't share a constant across the language
// boundary, so CandidateFactors above must be kept in sync with
// hedatu.dl.datasets.classification_dataset.UNROLL_FACTORS by hand.
static constexpr const char *ModelInputName = "embedding";
static constexpr const char *GateOutputName = "probabilities";
static constexpr const char *PickerOutputName = "logits";

#ifdef LLVM_HAVE_ONNXRUNTIME
namespace {

/// True (status consumed) iff \p Status is null; otherwise emits an error
/// describing \p What and releases \p Status. Verbatim copy of
/// MLLoopUnrollPass.cpp's own checkOrtStatus.
bool checkOrtStatus(LLVMContext &Ctx, const OrtApi *Api, OrtStatus *Status,
                    const Twine &What) {
  if (!Status)
    return true;
  Ctx.emitError(Twine("MLLoopUnrollPass2: ONNX Runtime error while ") + What +
               ": " + Api->GetErrorMessage(Status));
  Api->ReleaseStatus(Status);
  return false;
}

/// Thin wrapper around an ONNX Runtime session evaluating a model with ONE
/// named float-tensor input (shape [1, N]) and ONE named float-tensor
/// output (shape [1, M], M read back from the model's own output). Uses
/// the ORT C API directly, rather than the C++ wrapper (which reports
/// errors via C++ exceptions), since LLVM libraries are built without
/// exception support. Verbatim copy of MLLoopUnrollPass.cpp's own
/// OnnxFloatSession, reused here for BOTH the gate and the picker (each
/// gets its own instance, same OrtEnv).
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

/// Canonicalizes \p L (loop-simplify + LCSSA on its whole nest, same as
/// MLLoopUnrollPass.cpp does before ANY decision is applied -- both the ML
/// unroll path and the heuristic-fallback path below need it) and returns
/// whether anything changed.
static bool canonicalizeLoop(Loop *L, DominatorTree &DT, LoopInfo &LI,
                             ScalarEvolution &SE, AssumptionCache &AC) {
  bool Changed = simplifyLoop(L, &DT, &LI, &SE, &AC, nullptr,
                              /*PreserveLCSSA=*/false);
  Changed |= formLCSSARecursively(*L->getOutermostLoop(), DT, &LI, &SE);
  return Changed;
}

/// Falls back to LoopUnrollPass's own cost-model heuristic for \p L, via
/// tryToUnrollLoop() -- the exact per-loop entry point LoopUnrollPass::run()
/// itself calls (LoopUnrollPass.h) -- instead of leaving the loop untouched.
/// Mirrors the old-PM LoopUnroll::runOnLoop's own call shape (no profile
/// info available in this pass, same as MLLoopUnrollPass.cpp): every
/// Provided* parameter left at its cl::opt-driven default by passing
/// std::nullopt, same as a plain, unconfigured LoopUnrollPass would see at
/// the pipeline's default settings.
static bool fallBackToHeuristic(Loop *L, DominatorTree &DT, LoopInfo &LI,
                                ScalarEvolution &SE,
                                const TargetTransformInfo &TTI,
                                AssumptionCache &AC,
                                OptimizationRemarkEmitter &ORE) {
  LoopUnrollResult Result = tryToUnrollLoop(
      L, DT, &LI, SE, TTI, AC, ORE, /*BFI=*/nullptr, /*PSI=*/nullptr,
      /*PreserveLCSSA=*/true, /*OptLevel=*/3, /*OnlyFullUnroll=*/false,
      /*OnlyWhenForced=*/false, /*ForgetAllSCEV=*/false,
      /*ProvidedCount=*/std::nullopt, /*ProvidedThreshold=*/std::nullopt,
      /*ProvidedAllowPartial=*/std::nullopt, /*ProvidedRuntime=*/std::nullopt,
      /*ProvidedUpperBound=*/std::nullopt, /*ProvidedAllowPeeling=*/std::nullopt,
      /*ProvidedAllowProfileBasedPeeling=*/std::nullopt,
      /*ProvidedFullUnrollMaxCount=*/std::nullopt);
  return Result != LoopUnrollResult::Unmodified;
}

/// Applies \p ChosenFactor to \p L via UnrollLoop -- verbatim copy of the
/// per-loop body MLLoopUnrollPass.cpp's own run() uses once a factor has
/// been chosen (see that file for the full rationale on each ULO field).
static bool applyChosenFactor(Loop *L, unsigned ChosenFactor,
                              DominatorTree &DT, LoopInfo &LI,
                              ScalarEvolution &SE, AssumptionCache &AC,
                              const TargetTransformInfo &TTI,
                              OptimizationRemarkEmitter &ORE) {
  TargetTransformInfo::UnrollingPreferences UP = gatherUnrollingPreferences(
      L, SE, TTI, /*BFI=*/nullptr, /*PSI=*/nullptr, ORE, /*OptLevel=*/3,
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

  LoopUnrollResult Result = UnrollLoop(L, ULO, &LI, &SE, &DT, &AC, &TTI, &ORE,
                                       /*PreserveLCSSA=*/true);
  return Result != LoopUnrollResult::Unmodified;
}

PreservedAnalyses MLLoopUnrollPass2::run(Function &F,
                                         FunctionAnalysisManager &AM) {
  auto &LI = AM.getResult<LoopAnalysis>(F);
  if (LI.empty())
    return PreservedAnalyses::all();

  const ir2vec::Vocabulary *Vocab =
      AM.getResult<ModuleAnalysisManagerFunctionProxy>(F)
          .getCachedResult<IR2VecVocabAnalysis>(*F.getParent());
  if (!Vocab || !Vocab->isValid()) {
    F.getContext().emitError(
        "MLLoopUnrollPass2: IR2Vec vocabulary unavailable for '" +
        F.getName() +
        "' (was require<ir2vec-vocab> run first?); skipping function.");
    return PreservedAnalyses::all();
  }

#ifdef LLVM_HAVE_ONNXRUNTIME
  if (MLLoopUnroll2GateModelPath.empty() || MLLoopUnroll2PickerModelPath.empty()) {
    F.getContext().emitError(
        "MLLoopUnrollPass2: both -ml-loop-unroll2-gate-model-path and "
        "-ml-loop-unroll2-picker-model-path must be set; skipping function '" +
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
        "MLLoopUnrollPass2: failed to create IR2Vec embedder for '" +
        F.getName() + "'; skipping function.");
    return PreservedAnalyses::all();
  }

  unsigned Dim = Vocab->getDimension();

  // Build every *source loop's* fragments/live-ins/static features NOW --
  // before any canonicalization/UnrollLoop() mutates the function. Same
  // rationale as MLLoopUnrollPass.cpp's own identical comment: this is the
  // shared builder LoopSamplePrinterPass uses for training-data extraction,
  // grouping by (hedatu.loop.id, origin function, inlinedAt chain), so the
  // two can never drift apart. Requires -stamp-loop-ids to be active
  // (PassBuilderPipelines.cpp forces it on automatically alongside
  // -enable-ml-loop-unroll2).
  // A named static-feature list (an export's manifest) may draw on the
  // unroll features, so compute them with the same analyses
  // LoopSamplePrinterPass uses for training data. This puts every fragment
  // loop into loop-simplify + LCSSA form, so the function counts as changed.
  SmallVector<StringRef, 32> NamedFeatures;
  StringRef(MLLoopUnroll2StaticFeatureNames)
      .split(NamedFeatures, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
  auto &LAIs = AM.getResult<LoopAccessAnalysis>(F);
  ProfileSummaryInfo *PSI =
      AM.getResult<ModuleAnalysisManagerFunctionProxy>(F)
          .getCachedResult<ProfileSummaryAnalysis>(*F.getParent());
  UnrollFeatureAnalyses UA{LI,  DT,  AC, ORE, AM.getResult<BlockFrequencyAnalysis>(F),
                           PSI, &LAIs};
  // Every loop's header, children before parents, read before
  // buildLoopSamples transforms anything (see the comment above the
  // SampledHeaders below for why only headers are kept).
  SmallVector<Loop *, 16> Preorder = LI.getLoopsInPreorder();
  SmallVector<BasicBlock *, 16> LoopHeaders;
  for (Loop *L : reverse(Preorder))
    LoopHeaders.push_back(L->getHeader());
  SmallVector<hedatu::LoopSample, 0> Samples = hedatu::buildLoopSamples(
      LI, SE, Embedder.get(), Dim, TTI, NamedFeatures.empty() ? nullptr : &UA);
  if (!NamedFeatures.empty())
    LAIs.clear();

  // Loops no sample holds (outer loops, extra copies of a
  // source loop that do not fit a sample's one slot per role) are not the
  // model's to decide; LoopUnrollPass, which this pass replaces, still
  // visits them. Like its worklist they are fixed before any
  // transformation, children before parents -- kept as header blocks and
  // resolved to the current Loop when visited, since unrolling can delete
  // Loop objects.
  SmallPtrSet<const BasicBlock *, 32> SampledHeaders;
  for (const hedatu::LoopSample &Sample : Samples)
    for (const std::optional<hedatu::FragmentSample> &Frag : Sample.Fragments)
      if (Frag)
        SampledHeaders.insert(Frag->L->getHeader());
  erase_if(LoopHeaders, [&](BasicBlock *Header) { return SampledHeaders.contains(Header); });

  const OrtApi *Api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
  if (!Api) {
    F.getContext().emitError(
        "MLLoopUnrollPass2: failed to obtain the ONNX Runtime C API (version "
        "mismatch against the linked libonnxruntime)");
    return PreservedAnalyses::all();
  }

  OrtEnv *Env = nullptr;
  if (!checkOrtStatus(F.getContext(), Api,
                      Api->CreateEnv(ORT_LOGGING_LEVEL_WARNING,
                                     "ml-loop-unroll2", &Env),
                      "creating the ONNX Runtime environment"))
    return PreservedAnalyses::all();
  scope_exit EnvGuard([&] { Api->ReleaseEnv(Env); });

  OnnxFloatSession GateSession(F.getContext(), Api, Env, MLLoopUnroll2GateModelPath);
  if (!GateSession.isValid())
    return PreservedAnalyses::all();
  OnnxFloatSession PickerSession(F.getContext(), Api, Env, MLLoopUnroll2PickerModelPath);
  if (!PickerSession.isValid())
    return PreservedAnalyses::all();

  errs() << "MLLoopUnrollPass2: activated for function '" << F.getName()
         << "' (gate=" << MLLoopUnroll2GateModelPath
         << ", gate_feature_kind=" << MLLoopUnroll2GateFeatureKind.getValue()
         << ", threshold=" << MLLoopUnroll2Threshold.getValue()
         << ", picker=" << MLLoopUnroll2PickerModelPath
         << ", vocab dim=" << Dim << ")\n";

  bool Changed = !NamedFeatures.empty() && !Samples.empty();
  for (hedatu::LoopSample &Sample : Samples) {
    ir2vec::Embedding MeanVec = meanEmbedding(Sample, Dim);
    std::vector<float> FullInput(MeanVec.begin(), MeanVec.end());
    if (NamedFeatures.empty()) {
      auto StaticFeats = aggregateStaticFeatures(Sample);
      FullInput.insert(FullInput.end(), StaticFeats.begin(), StaticFeats.end());
    } else {
      StringRef Missing;
      std::optional<SmallVector<float, 32>> StaticFeats =
          namedStaticFeatures(Sample, NamedFeatures, Missing);
      if (!StaticFeats) {
        F.getContext().emitError("MLLoopUnrollPass2: static feature '" +
                                 Missing + "' (from "
                                 "-ml-loop-unroll2-static-feature-names) is "
                                 "not computed for this loop");
        break;
      }
      FullInput.insert(FullInput.end(), StaticFeats->begin(), StaticFeats->end());
    }

    SmallVector<Loop *, 3> SampleLoops;
    for (const std::optional<hedatu::FragmentSample> &Frag : Sample.Fragments)
      if (Frag)
        SampleLoops.push_back(Frag->L);
    Loop *AnchorLoop = SampleLoops.front();

    std::vector<float> GateInput = selectGateFeatures(FullInput, Dim);
    std::optional<std::vector<float>> GateProbs =
        GateSession.run(ModelInputName, GateInput, GateOutputName);
    if (!GateProbs || GateProbs->size() != 2) {
      // An error describing the failure has already been emitted by
      // OnnxFloatSession::run(); stop processing this function's remaining
      // loops rather than guessing.
      break;
    }
    // Column order matches hedatu's gate.GBTGate/MLPGate export: index 0 =
    // P(NOT_WINNER), index 1 = P(WINNER) (alphabetical class order, the
    // same convention both gate model types were exported with).
    float ProbWinner = (*GateProbs)[1];
    bool Proceed = ProbWinner >= MLLoopUnroll2Threshold;

    unsigned ChosenFactor = 1;
    if (Proceed) {
      std::optional<std::vector<float>> Logits =
          PickerSession.run(ModelInputName, FullInput, PickerOutputName);
      if (!Logits || Logits->size() != CandidateFactors.size())
        break;
      unsigned FactorIdx = static_cast<unsigned>(std::distance(
          Logits->begin(), std::max_element(Logits->begin(), Logits->end())));
      ChosenFactor = CandidateFactors[FactorIdx];
    }

    if (Proceed) {
      ORE.emit([&]() {
        return OptimizationRemark(DEBUG_TYPE, "MLUnroll2Decision",
                                  AnchorLoop->getStartLoc(),
                                  AnchorLoop->getHeader())
               << "gate proceeds (P(WINNER)=" << ore::NV("ProbWinner", ProbWinner)
               << "); picker chose factor "
               << ore::NV("Factor", static_cast<int>(ChosenFactor));
      });
    } else {
      ORE.emit([&]() {
        return OptimizationRemark(DEBUG_TYPE, "MLUnroll2Decision",
                                  AnchorLoop->getStartLoc(),
                                  AnchorLoop->getHeader())
               << "gate declines (P(WINNER)=" << ore::NV("ProbWinner", ProbWinner)
               << "); falling back to the default heuristic";
      });
    }

    for (Loop *L : SampleLoops) {
      Changed |= canonicalizeLoop(L, DT, LI, SE, AC);

      if (!L->getLoopPreheader() || !L->getLoopLatch())
        continue;

      if (Proceed && ChosenFactor == 1 && MLLoopUnroll2Factor1NoUnroll) {
        LLVM_DEBUG(dbgs() << "MLLoopUnroll2: source loop '"
                          << Sample.Key.HedatuID
                          << "' model chose factor 1, left un-unrolled\n");
        continue;
      }

      if (!Proceed || ChosenFactor == 1) {
        // Either the gate declined (NOT_WINNER) or the picker itself chose
        // "don't bother" -- give the default heuristic a real chance at
        // this loop instead of leaving it untouched, same fix the project's
        // own ISSUES.md #1 already validated for the single-model pass.
        LLVM_DEBUG(dbgs() << "MLLoopUnroll2: source loop '"
                          << Sample.Key.HedatuID
                          << "' falling back to the default heuristic ("
                          << (Proceed ? "picker chose factor 1" : "gate: not proceed")
                          << ")\n");
        Changed |= fallBackToHeuristic(L, DT, LI, SE, TTI, AC, ORE);
        continue;
      }

      LLVM_DEBUG(dbgs() << "MLLoopUnroll2: source loop '" << Sample.Key.HedatuID
                        << "' model chose factor " << ChosenFactor << "\n");
      Changed |= applyChosenFactor(L, ChosenFactor, DT, LI, SE, AC, TTI, ORE);
    }
  }

  for (BasicBlock *Header : LoopHeaders) {
    Loop *L = LI.getLoopFor(Header);
    if (!L || L->getHeader() != Header)
      continue;
    Changed |= canonicalizeLoop(L, DT, LI, SE, AC);
    if (L->getLoopPreheader() && L->getLoopLatch())
      Changed |= fallBackToHeuristic(L, DT, LI, SE, TTI, AC, ORE);
  }

  if (!Changed)
    return PreservedAnalyses::all();
  return getLoopPassPreservedAnalyses();
#else
  F.getContext().emitError(
      "MLLoopUnrollPass2 requires LLVM built with LLVM_HAVE_ONNXRUNTIME "
      "(see llvm/docs/MLGO.rst); skipping.");
  return PreservedAnalyses::all();
#endif
}
