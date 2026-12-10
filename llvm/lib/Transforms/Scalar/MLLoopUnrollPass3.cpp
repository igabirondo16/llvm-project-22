//===- MLLoopUnrollPass3.cpp - factor-wise ML loop unroller --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// See MLLoopUnrollPass3.h. The feature flattening mirrors hedatu's
// src/hedatu/loop_unrolling_dataset/ir_extractor/bundles.py
// (build_families, _merge_features, _unroll_features) and the sample
// printer's "%.10g" serialization; keep the three in sync by hand.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/MLLoopUnrollPass3.h"
#include "llvm/ADT/PriorityWorklist.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/LoopAccessAnalysis.h"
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
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Scalar/LoopFeaturePrinter.h"
#include "llvm/Transforms/Scalar/LoopSampleBuilder.h"
#include "llvm/Transforms/Scalar/LoopUnrollPass.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/LoopUtils.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifdef LLVM_HAVE_ONNXRUNTIME
#include "onnxruntime_c_api.h"
#endif

using namespace llvm;

#define DEBUG_TYPE "ml-loop-unroll3"

static cl::opt<std::string> ModelPath(
    "ml-loop-unroll3-model-path", cl::Optional,
    cl::desc("model.onnx of hedatu's export_onnx.py: input \"features\" "
             "[rows, F] float, output \"gain\" [rows] float (predicted log "
             "speedup of each row's LUF over -O3)."));

static cl::opt<std::string> FeaturesPath(
    "ml-loop-unroll3-features-path", cl::Optional,
    cl::desc("features.json of the same export: column names (\"features\"), "
             "candidate LUFs (\"options\") and margin (\"margin_log\")."));

static cl::opt<double> MarginOverride(
    "ml-loop-unroll3-margin", cl::init(-1.0), cl::Hidden,
    cl::desc("Minimum predicted log gain to leave -O3; negative = the "
             "export's margin_log."));

static cl::opt<unsigned> ForceFactor(
    "ml-loop-unroll3-force-factor", cl::init(0), cl::Hidden,
    cl::desc("Skip the model and apply this LUF to every in-scope loop "
             "(checks against hedatu_unroll_count builds); 0 = off."));

static cl::opt<std::string> PlanPath(
    "ml-loop-unroll3-plan", cl::Optional, cl::Hidden,
    cl::desc("JSON object {\"<hedatu.loop.id>\": LUF}: apply exactly these "
             "LUFs (0 = -O3 heuristic) and skip the model. Used by the "
             "two-step build: per-loop feature variants and the final "
             "compile."));

static cl::opt<std::string> DumpPath(
    "ml-loop-unroll3-dump", cl::Optional, cl::Hidden,
    cl::desc("Append one JSON line per source loop (key, scope, flattened "
             "features, gains, decision) to this file."));

namespace {

/// Keys maxed rather than summed when merging fragments (bundles.py
/// FEATURE_MAX_KEYS).
const StringSet<> &maxKeys() {
  static const StringSet<> Keys = {
      "trip_count",           "trip_count_known",      "trip_count_max",
      "trip_multiple",        "backedge_computable",   "estimated_trip_count",
      "parent_trip_count",    "loop_depth",            "num_blocks_in_lp",
      "is_rotated_form",      "is_loop_simplify_form", "has_dedicated_exits",
      "num_sibling_loops",    "in_optsize_function",   "has_unroll_enable",
      "has_unroll_disable",   "explicit_unroll_count", "has_vectorize_enable",
      "is_already_vectorized", "max_result_uses",
  };
  return Keys;
}

/// The mLOOP family's keys (bundles.py MLOOP_KEYS); every other merged key
/// is a static_features column.
const StringSet<> &mloopKeys() {
  static const StringSet<> Keys = {
      "num_instr",          "num_float_ops",         "num_phis",
      "num_branches",       "num_calls",             "num_operands",
      "num_preds",          "num_memory_ops",        "num_succ",
      "num_unique_predicates", "ends_with_unreachable", "trip_count",
      "ends_with_return",   "num_uses",              "ends_with_cond_branch",
      "num_blocks_in_lp",   "ends_with_branch",      "loop_depth",
  };
  return Keys;
}

/// The value as the sample printer writes it ("%.10g") and Python reads it.
double printed(double Value) {
  char Buffer[64];
  std::snprintf(Buffer, sizeof(Buffer), "%.10g", Value);
  return std::strtod(Buffer, nullptr);
}

using FeatureMap = std::map<std::string, double>;

/// Flattens one source loop into "family.name" columns (bundles.py
/// build_families: static_features, mLOOP, unroll).
FeatureMap flatten(const hedatu::LoopSample &Sample) {
  FeatureMap Merged;
  for (const std::optional<hedatu::FragmentSample> &Frag : Sample.Fragments) {
    if (!Frag)
      continue;
    for (const auto &[Name, Raw] : Frag->Features) {
      double Value = printed(Raw);
      auto [It, Inserted] = Merged.try_emplace(Name.str(), Value);
      if (Inserted)
        continue;
      if (maxKeys().contains(Name))
        It->second = std::max(It->second, Value);
      else
        It->second += Value;
    }
  }
  FeatureMap Columns;
  for (const auto &[Name, Value] : Merged)
    Columns[(mloopKeys().contains(Name) ? "mLOOP." : "static_features.") + Name] =
        Value;

  using hedatu::FragmentRole;
  auto HasUnroll = [&](FragmentRole Role) {
    const std::optional<hedatu::FragmentSample> &Frag = Sample.fragment(Role);
    return Frag && !Frag->UnrollFeatures.empty();
  };
  const hedatu::FragmentSample *Hot = nullptr;
  for (FragmentRole Role : {FragmentRole::MainVector, FragmentRole::Scalar,
                            FragmentRole::EpilogueVector})
    if (HasUnroll(Role)) {
      Hot = &*Sample.fragment(Role);
      break;
    }
  if (!Hot)
    return Columns;
  FeatureMap Unroll;
  for (const auto &[Name, Raw] : Hot->UnrollFeatures)
    Unroll[Name.str()] = printed(Raw);
  double SourceIterations = Unroll["vf"] * Unroll["ic"];
  FeatureMap Extra;
  for (const auto &[Name, Value] : Unroll) {
    StringRef Key(Name);
    if (Key.consume_back("_per_iter"))
      Extra[(Key + "_per_src_iter").str()] = Value / SourceIterations;
  }
  bool HasVectorBody = HasUnroll(FragmentRole::MainVector);
  Extra["has_vector_body"] = HasVectorBody;
  Extra["has_epilogue_vector"] = HasUnroll(FragmentRole::EpilogueVector);
  Extra["has_scalar_remainder"] = HasVectorBody && HasUnroll(FragmentRole::Scalar);
  Unroll.insert(Extra.begin(), Extra.end());
  for (const auto &[Name, Value] : Unroll)
    Columns["unroll." + Name] = Value;
  return Columns;
}

/// The export's contract (features.json).
struct Contract {
  std::vector<std::string> Columns;
  std::vector<unsigned> Options;
  double Margin = 0.0;
};

std::optional<Contract> readContract(LLVMContext &Ctx) {
  auto Buffer = MemoryBuffer::getFile(FeaturesPath);
  if (!Buffer) {
    Ctx.emitError("MLLoopUnrollPass3: cannot read " + FeaturesPath);
    return std::nullopt;
  }
  Expected<json::Value> Parsed = json::parse((*Buffer)->getBuffer());
  if (!Parsed) {
    Ctx.emitError("MLLoopUnrollPass3: bad JSON in " + FeaturesPath + ": " +
                  toString(Parsed.takeError()));
    return std::nullopt;
  }
  const json::Object *Root = Parsed->getAsObject();
  const json::Array *Names = Root ? Root->getArray("features") : nullptr;
  const json::Array *Options = Root ? Root->getArray("options") : nullptr;
  std::optional<double> Margin = Root ? Root->getNumber("margin_log") : std::nullopt;
  if (!Names || !Options || !Margin) {
    Ctx.emitError("MLLoopUnrollPass3: " + FeaturesPath +
                  " needs features, options and margin_log");
    return std::nullopt;
  }
  Contract C;
  for (const json::Value &Name : *Names)
    C.Columns.push_back(Name.getAsString().value_or("").str());
  for (const json::Value &Option : *Options)
    C.Options.push_back(static_cast<unsigned>(Option.getAsInteger().value_or(0)));
  C.Margin = MarginOverride >= 0 ? MarginOverride.getValue() : *Margin;
  return C;
}

/// The -ml-loop-unroll3-plan file, read once per process.
const std::map<std::string, unsigned> *plan(LLVMContext &Ctx) {
  static std::optional<std::map<std::string, unsigned>> Plan;
  static bool Read = false;
  if (Read || PlanPath.empty()) {
    Read = true;
    return Plan ? &*Plan : nullptr;
  }
  Read = true;
  auto Buffer = MemoryBuffer::getFile(PlanPath);
  Expected<json::Value> Parsed =
      Buffer ? json::parse((*Buffer)->getBuffer())
             : Expected<json::Value>(createStringError("cannot read file"));
  const json::Object *Root = Parsed ? Parsed->getAsObject() : nullptr;
  if (!Root) {
    if (!Parsed)
      consumeError(Parsed.takeError());
    Ctx.emitError("MLLoopUnrollPass3: bad plan " + PlanPath);
    return nullptr;
  }
  Plan.emplace();
  for (const auto &[Key, Value] : *Root)
    (*Plan)[Key.str()] = static_cast<unsigned>(Value.getAsInteger().value_or(0));
  return &*Plan;
}

/// One float row per candidate LUF, columns in contract order; NaN for a
/// column the loop does not have (training's missing value).
std::vector<float> modelInput(const FeatureMap &Columns, const Contract &C) {
  std::vector<float> Input;
  Input.reserve(C.Options.size() * C.Columns.size());
  for (unsigned Factor : C.Options)
    for (const std::string &Name : C.Columns) {
      if (Name == "log2_luf") {
        Input.push_back(static_cast<float>(std::log2(Factor)));
        continue;
      }
      auto It = Columns.find(Name);
      Input.push_back(It == Columns.end() ? std::numeric_limits<float>::quiet_NaN()
                                          : static_cast<float>(It->second));
    }
  return Input;
}

#ifdef LLVM_HAVE_ONNXRUNTIME
/// The gain model: one ONNX Runtime session for the whole process (the C
/// API, since LLVM is built without exceptions).
class GainModel {
public:
  static GainModel *get(LLVMContext &Ctx) {
    static std::unique_ptr<GainModel> Model;
    static bool Tried = false;
    if (!Tried) {
      Tried = true;
      auto Candidate = std::unique_ptr<GainModel>(new GainModel(Ctx));
      if (Candidate->Session)
        Model = std::move(Candidate);
    }
    return Model.get();
  }

  /// Gains of \p Rows rows of \p Width columns, or nullopt on error.
  std::optional<std::vector<float>> run(LLVMContext &Ctx, std::vector<float> Input,
                                        size_t Rows, size_t Width) {
    std::array<int64_t, 2> Shape{static_cast<int64_t>(Rows),
                                 static_cast<int64_t>(Width)};
    OrtValue *Tensor = nullptr;
    if (!check(Ctx, Api->CreateTensorWithDataAsOrtValue(
                        Memory, Input.data(), Input.size() * sizeof(float),
                        Shape.data(), Shape.size(),
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &Tensor),
               "creating the input tensor"))
      return std::nullopt;
    scope_exit TensorGuard([&] { Api->ReleaseValue(Tensor); });
    const char *InputNames[] = {"features"};
    const char *OutputNames[] = {"gain"};
    const OrtValue *Inputs[] = {Tensor};
    OrtValue *Output = nullptr;
    if (!check(Ctx, Api->Run(Session, nullptr, InputNames, Inputs, 1, OutputNames,
                             1, &Output),
               "running the model"))
      return std::nullopt;
    scope_exit OutputGuard([&] { Api->ReleaseValue(Output); });
    float *Data = nullptr;
    if (!check(Ctx, Api->GetTensorMutableData(Output, reinterpret_cast<void **>(&Data)),
               "reading the gains"))
      return std::nullopt;
    return std::vector<float>(Data, Data + Rows);
  }

private:
  explicit GainModel(LLVMContext &Ctx)
      : Api(OrtGetApiBase()->GetApi(ORT_API_VERSION)) {
    if (!Api) {
      Ctx.emitError("MLLoopUnrollPass3: ONNX Runtime API version mismatch");
      return;
    }
    if (!check(Ctx, Api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "ml-loop-unroll3", &Env),
               "creating the environment"))
      return;
    OrtSessionOptions *Options = nullptr;
    if (!check(Ctx, Api->CreateSessionOptions(&Options), "creating session options"))
      return;
    scope_exit OptionsGuard([&] { Api->ReleaseSessionOptions(Options); });
    Api->SetIntraOpNumThreads(Options, 1);
    if (!check(Ctx, Api->CreateSession(Env, ModelPath.c_str(), Options, &Session),
               "loading " + ModelPath))
      return;
    check(Ctx, Api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &Memory),
          "creating CPU memory info");
  }

  bool check(LLVMContext &Ctx, OrtStatus *Status, const Twine &What) {
    if (!Status)
      return true;
    Ctx.emitError("MLLoopUnrollPass3: ONNX Runtime error while " + What + ": " +
                  Api->GetErrorMessage(Status));
    Api->ReleaseStatus(Status);
    return false;
  }

  const OrtApi *Api = nullptr;
  OrtEnv *Env = nullptr;
  OrtSession *Session = nullptr;
  OrtMemoryInfo *Memory = nullptr;
};
#endif // LLVM_HAVE_ONNXRUNTIME

/// What the pass does with one source loop.
struct Decision {
  bool InScope = false;
  unsigned Factor = 0; // 0 = leave to the default heuristic (-O3).
  std::vector<float> Gains;
};

Decision decide(LLVMContext &Ctx, const hedatu::LoopSample &Sample,
                const FeatureMap &Columns, const std::optional<Contract> &C) {
  Decision D;
  auto Known = Columns.find("static_features.trip_count_known");
  D.InScope = !Sample.Ambiguous && Known != Columns.end() && Known->second == 0;
  if (const std::map<std::string, unsigned> *Plan = plan(Ctx)) {
    auto It = Plan->find(Sample.Key.HedatuID);
    D.Factor = It == Plan->end() ? 0 : It->second;
    return D;
  }
  if (!D.InScope)
    return D;
  if (ForceFactor) {
    D.Factor = ForceFactor;
    return D;
  }
  if (!C)
    return D;
#ifdef LLVM_HAVE_ONNXRUNTIME
  GainModel *Model = GainModel::get(Ctx);
  if (!Model)
    return D;
  std::optional<std::vector<float>> Gains =
      Model->run(Ctx, modelInput(Columns, *C), C->Options.size(), C->Columns.size());
  if (!Gains)
    return D;
  D.Gains = *Gains;
  double Best = C->Margin;
  for (size_t I = 0; I != D.Gains.size(); ++I)
    if (D.Gains[I] > Best) {
      Best = D.Gains[I];
      D.Factor = C->Options[I];
    }
#else
  Ctx.emitError("MLLoopUnrollPass3 needs LLVM built with LLVM_HAVE_ONNXRUNTIME");
#endif
  return D;
}

void dump(const Function &F, const hedatu::LoopSample &Sample,
          const FeatureMap &Columns, const Decision &D) {
  std::error_code EC;
  raw_fd_ostream OS(DumpPath, EC, sys::fs::OF_Append | sys::fs::OF_Text);
  if (EC)
    return;
  json::Object Features;
  for (const auto &[Name, Value] : Columns)
    Features[Name] = Value;
  json::Array Gains;
  for (float Gain : D.Gains)
    Gains.push_back(Gain);
  int64_t StartLine = 0, EndLine = 0;
  for (const std::optional<hedatu::FragmentSample> &Frag : Sample.Fragments)
    if (Frag) {
      Loop::LocRange Range = Frag->L->getLocRange();
      if (Range.getStart() && Range.getEnd()) {
        StartLine = Range.getStart().getLine();
        EndLine = Range.getEnd().getLine();
        break;
      }
    }
  json::Object Row{{"loop_id", Sample.Key.HedatuID},
                   {"start_line", StartLine},
                   {"end_line", EndLine},
                   {"origin", Sample.Key.OriginFunction},
                   {"inlined_at", Sample.Key.InlinedAt},
                   {"function", F.getName()},
                   {"in_scope", D.InScope},
                   {"factor", static_cast<int64_t>(D.Factor)},
                   {"gains", std::move(Gains)},
                   {"features", std::move(Features)}};
  OS << json::Value(std::move(Row)) << '\n';
}

} // namespace

PreservedAnalyses MLLoopUnrollPass3::run(Function &F, FunctionAnalysisManager &AM) {
  auto &LI = AM.getResult<LoopAnalysis>(F);
  if (LI.empty())
    return PreservedAnalyses::all();
  LLVMContext &Ctx = F.getContext();
  static std::optional<Contract> C;
  static bool ContractRead = false;
  if (!ContractRead) {
    ContractRead = true;
    if (!FeaturesPath.empty())
      C = readContract(Ctx);
  }

  auto &SE = AM.getResult<ScalarEvolutionAnalysis>(F);
  auto &TTI = AM.getResult<TargetIRAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  auto &AC = AM.getResult<AssumptionAnalysis>(F);
  auto &ORE = AM.getResult<OptimizationRemarkEmitterAnalysis>(F);
  auto &LAIs = AM.getResult<LoopAccessAnalysis>(F);
  ProfileSummaryInfo *PSI = AM.getResult<ModuleAnalysisManagerFunctionProxy>(F)
                                .getCachedResult<ProfileSummaryAnalysis>(*F.getParent());
  UnrollFeatureAnalyses UA{LI,  DT,  AC, ORE, AM.getResult<BlockFrequencyAnalysis>(F),
                           PSI, &LAIs};

  SmallVector<hedatu::LoopSample, 0> Samples =
      hedatu::buildLoopSamples(LI, SE, /*Emb=*/nullptr, 0, TTI, &UA);
  LAIs.clear();

  // Decide every loop first, from the untouched function.
  std::map<const BasicBlock *, unsigned> Forced;
  for (const hedatu::LoopSample &Sample : Samples) {
    FeatureMap Columns = flatten(Sample);
    Decision D = decide(Ctx, Sample, Columns, C);
    if (!DumpPath.empty())
      dump(F, Sample, Columns, D);
    Loop *Anchor = nullptr;
    for (const std::optional<hedatu::FragmentSample> &Frag : Sample.Fragments)
      if (Frag) {
        Anchor = Anchor ? Anchor : Frag->L;
        if (D.Factor)
          Forced[Frag->L->getHeader()] = D.Factor;
      }
    if (D.InScope && Anchor)
      ORE.emit([&]() {
        return OptimizationRemark(DEBUG_TYPE, "MLUnroll3Decision",
                                  Anchor->getStartLoc(), Anchor->getHeader())
               << "factor " << ore::NV("Factor", D.Factor)
               << (D.Factor ? "" : " (-O3 heuristic)");
      });
  }

  // Apply: LoopUnrollPass::run at -O3 verbatim (loop order, canonical
  // form, arguments), except that a chosen loop first gets the
  // hedatu_unroll_count pragma's llvm.loop.unroll.count, which
  // tryToUnrollLoop then honors exactly as for the training builds.
  AAResults &AA = AM.getResult<AAManager>(F);
  LoopAnalysisManager *LAM = nullptr;
  if (auto *LAMProxy = AM.getCachedResult<LoopAnalysisManagerFunctionProxy>(F))
    LAM = &LAMProxy->getManager();
  BlockFrequencyInfo *BFI = (PSI && PSI->hasProfileSummary())
                                ? &AM.getResult<BlockFrequencyAnalysis>(F)
                                : nullptr;
  bool Changed = !Samples.empty();
  for (const auto &L : LI) {
    Changed |= simplifyLoop(L, &DT, &LI, &SE, &AC, nullptr, false);
    Changed |= formLCSSARecursively(*L, DT, &LI, &SE);
  }
  SmallPriorityWorklist<Loop *, 4> Worklist;
  appendLoopsToWorklist(LI, Worklist);
  while (!Worklist.empty()) {
    Loop &L = *Worklist.pop_back_val();
    auto It = Forced.find(L.getHeader());
    if (It != Forced.end()) {
      addStringMetadataToLoop(&L, "llvm.loop.unroll.count", It->second);
      Changed = true;
    }
    std::optional<bool> AllowPeeling;
    if (PSI && PSI->hasHugeWorkingSetSize())
      AllowPeeling = false;
    std::string LoopName = std::string(L.getName());
    LoopUnrollResult Result = tryToUnrollLoop(
        &L, DT, &LI, SE, TTI, AC, ORE, BFI, PSI, /*PreserveLCSSA=*/true,
        /*OptLevel=*/3, /*OnlyFullUnroll=*/false, /*OnlyWhenForced=*/false,
        /*ForgetAllSCEV=*/false, std::nullopt, std::nullopt, std::nullopt,
        std::nullopt, std::nullopt, AllowPeeling, std::nullopt, std::nullopt, &AA);
    Changed |= Result != LoopUnrollResult::Unmodified;
    if (LAM && Result == LoopUnrollResult::FullyUnrolled)
      LAM->clear(L, LoopName);
  }
  if (!Changed)
    return PreservedAnalyses::all();
  return getLoopPassPreservedAnalyses();
}
