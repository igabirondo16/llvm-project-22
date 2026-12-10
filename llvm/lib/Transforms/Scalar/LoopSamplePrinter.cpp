//===- LoopSamplePrinter.cpp - Per-source-loop training data dumper ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Serializes hedatu::buildLoopSamples's output, one JSON row per source
// loop, for building loop-unroll training data. See LoopSamplePrinter.h and
// LoopSampleBuilder.h.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopSamplePrinter.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/IR2Vec.h"
#include "llvm/Analysis/LoopAccessAnalysis.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/ProfileSummaryInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Scalar/LoopFacts.h"
#include "llvm/Transforms/Scalar/LoopSampleBuilder.h"
#include "llvm/Transforms/Scalar/Perfograph/Writers.h"

#include <system_error>

using namespace llvm;
using namespace llvm::hedatu;

#define DEBUG_TYPE "loop-sample-printer"

cl::opt<std::string> llvm::EmitLoopSamplesDir(
    "emit-loop-samples", cl::init(""), cl::Hidden, cl::value_desc("dir"),
    cl::desc("Emit one JSON row per source loop (static features + IR2Vec "
             "embeddings, grouped by role) into this directory, at the "
             "point LoopUnrollPass runs. For building loop-unroll training "
             "data. See LoopSamplePrinterPass."));

static cl::opt<bool> EmitLoopGraphs(
    "emit-loop-graphs", cl::init(false), cl::Hidden,
    cl::desc("With -emit-loop-samples, also write each source loop's "
             "ProGraML-style graph (see LoopGraphBuilder.h) under \"graph\"."));

static cl::opt<bool> EmitLoopGraphFullText(
    "emit-loop-graph-full-text", cl::init(false), cl::Hidden,
    cl::desc("With -emit-loop-graphs, also write every graph node's printed "
             "IR (\"node_full_text\"), for inspection."));

static cl::opt<bool> EmitLoopPerfographs(
    "emit-loop-perfographs", cl::init(false), cl::Hidden,
    cl::desc("With -emit-loop-samples, also write each source loop's "
             "PERFOGRAPH-style graph (see Perfograph/GraphBuilder.h, all "
             "layers on) under \"perfograph\"."));

static cl::opt<bool> EmitLoopPerfographFullText(
    "emit-loop-perfograph-full-text", cl::init(false), cl::Hidden,
    cl::desc("With -emit-loop-perfographs, also fill every node's "
             "\"full_text\" with its printed IR, for inspection."));

static cl::opt<bool> EmitLoopFacts(
    "emit-loop-facts", cl::init(false), cl::Hidden,
    cl::desc("With -emit-loop-samples, also write the facts of each source "
             "loop's variables (see LoopFacts.h) under \"facts\". Needs -g."));

static void writeJSONString(raw_ostream &OS, StringRef S) {
  OS << '"';
  for (unsigned char C : S) {
    switch (C) {
    case '"':
      OS << "\\\"";
      break;
    case '\\':
      OS << "\\\\";
      break;
    case '\n':
      OS << "\\n";
      break;
    case '\r':
      OS << "\\r";
      break;
    case '\t':
      OS << "\\t";
      break;
    default:
      if (C < 0x20)
        OS << format("\\u%04x", static_cast<unsigned>(C));
      else
        OS << static_cast<char>(C);
    }
  }
  OS << '"';
}

static void writeEmbedding(raw_ostream &OS, StringRef Key,
                           const ir2vec::Embedding &E) {
  OS << ",\"" << Key << "\":[";
  for (size_t I = 0, N = E.size(); I != N; ++I) {
    if (I)
      OS << ',';
    OS << format("%.9g", E[I]);
  }
  OS << ']';
}

static void writeFeatureRow(raw_ostream &OS, StringRef Key,
                            const FeatureRow &Row) {
  OS << ",\"" << Key << "\":{";
  for (size_t I = 0, N = Row.size(); I != N; ++I) {
    if (I)
      OS << ',';
    writeJSONString(OS, Row[I].first);
    OS << ':' << format("%.10g", Row[I].second);
  }
  OS << '}';
}

static void writeRole(raw_ostream &OS, StringRef Key,
                      const std::optional<FragmentSample> &Frag,
                      bool HaveVocab) {
  OS << ",\"" << Key << "\":{";
  if (!Frag) {
    OS << "\"present\":false}";
    return;
  }
  OS << "\"present\":true,\"ir_loop_header\":";
  writeJSONString(OS, Frag->L->getHeader()->getName());
  OS << ",\"num_instrs\":" << Frag->NumInstrs
     << ",\"num_blocks\":" << Frag->L->getNumBlocks();
  writeFeatureRow(OS, "features", Frag->Features);
  if (!Frag->UnrollFeatures.empty())
    writeFeatureRow(OS, "unroll_features", Frag->UnrollFeatures);
  if (HaveVocab)
    writeEmbedding(OS, "body_sum", Frag->BodySum);
  OS << '}';
}

// Columnar, so a reader turns each list straight into a tensor:
// node_kind / node_role are the GraphNodeKind / GraphRole values, node_text
// the vocabulary tokens, and each edge is [flow, source, target, position]
// with flow a GraphEdgeFlow value.
static void writeGraph(raw_ostream &OS, const LoopGraph &G) {
  OS << ",\"graph\":{\"num_region_blocks\":" << G.NumRegionBlocks
     << ",\"num_glue_blocks\":" << G.NumGlueBlocks << ",\"node_kind\":[";
  ListSeparator KindSep(",");
  for (GraphNodeKind K : G.Kind)
    OS << KindSep << static_cast<unsigned>(K);
  OS << "],\"node_role\":[";
  ListSeparator RoleSep(",");
  for (GraphRole R : G.Role)
    OS << RoleSep << static_cast<unsigned>(R);
  OS << "],\"node_text\":[";
  ListSeparator TextSep(",");
  for (const std::string &T : G.Text) {
    OS << TextSep;
    writeJSONString(OS, T);
  }
  OS << ']';
  if (!G.FullText.empty()) {
    OS << ",\"node_full_text\":[";
    ListSeparator FullSep(",");
    for (const std::string &T : G.FullText) {
      OS << FullSep;
      writeJSONString(OS, T);
    }
    OS << ']';
  }
  OS << ",\"edges\":[";
  ListSeparator EdgeSep(",");
  for (const GraphEdge &E : G.Edges)
    OS << EdgeSep << '[' << static_cast<unsigned>(E.Flow) << ',' << E.Source
       << ',' << E.Target << ',' << E.Position << ']';
  OS << "]}";
}

// One object per variable; "constant" is a number or null, "live_out" a bool
// or null (unknown).
static void writeFacts(raw_ostream &OS, const LoopSample &Sample,
                       ScalarEvolution &SE) {
  SmallVector<Loop *, NumRoles> Fragments;
  for (const std::optional<FragmentSample> &Frag : Sample.Fragments)
    if (Frag)
      Fragments.push_back(Frag->L);
  OS << ",\"facts\":[";
  ListSeparator Sep(",");
  for (const VariableFacts &V : computeLoopFacts(Fragments, SE)) {
    OS << Sep << "{\"name\":";
    writeJSONString(OS, V.Name);
    OS << ",\"kind\":";
    writeJSONString(OS, V.Kind);
    OS << ",\"line\":" << V.Line << ",\"constant\":"
       << (V.Constant.empty() ? "null" : V.Constant)
       << ",\"constant_memory\":" << (V.ConstantMemory ? "true" : "false")
       << ",\"in_memory\":" << (V.InMemory ? "true" : "false")
       << ",\"written\":" << (V.Written ? "true" : "false")
       << ",\"assigned\":" << (V.Assigned ? "true" : "false")
       << ",\"live_out\":"
       << (!V.LiveOut ? "null" : *V.LiveOut ? "true" : "false") << '}';
  }
  OS << ']';
}

PreservedAnalyses LoopSamplePrinterPass::run(Function &F,
                                             FunctionAnalysisManager &AM) {
  std::string Dir = OutputDir.empty() ? EmitLoopSamplesDir : OutputDir;
  if (Dir.empty()) {
    F.getContext().emitError("LoopSamplePrinterPass: no output directory set "
                             "(use -emit-loop-samples=<dir>)");
    return PreservedAnalyses::all();
  }

  auto &LI = AM.getResult<LoopAnalysis>(F);
  if (LI.empty())
    return PreservedAnalyses::all();
  auto &SE = AM.getResult<ScalarEvolutionAnalysis>(F);
  auto &TTI = AM.getResult<TargetIRAnalysis>(F);

  // The vocabulary is optional: feature-only runs (no -ir2vec-vocab-path)
  // still get a row, just without any embedding field.
  const ir2vec::Vocabulary *Vocab =
      AM.getResult<ModuleAnalysisManagerFunctionProxy>(F)
          .getCachedResult<IR2VecVocabAnalysis>(*F.getParent());
  std::unique_ptr<ir2vec::Embedder> EmbedderOwner;
  unsigned Dim = 0;
  StringRef KindStr;
  if (Vocab && Vocab->isValid()) {
    EmbedderOwner =
        ir2vec::Embedder::create(ir2vec::IR2VecEmbeddingKind, F, *Vocab);
    if (EmbedderOwner) {
      Dim = Vocab->getDimension();
      KindStr = ir2vec::IR2VecEmbeddingKind == IR2VecKind::FlowAware
                   ? "flow-aware"
                   : "symbolic";
    }
  }
  const ir2vec::Embedder *Emb = EmbedderOwner.get();
  const bool HaveVocab = Emb != nullptr;

  ProfileSummaryInfo *PSI =
      AM.getResult<ModuleAnalysisManagerFunctionProxy>(F)
          .getCachedResult<ProfileSummaryAnalysis>(*F.getParent());
  auto &LAIs = AM.getResult<LoopAccessAnalysis>(F);
  UnrollFeatureAnalyses UA{LI,
                           AM.getResult<DominatorTreeAnalysis>(F),
                           AM.getResult<AssumptionAnalysis>(F),
                           AM.getResult<OptimizationRemarkEmitterAnalysis>(F),
                           AM.getResult<BlockFrequencyAnalysis>(F),
                           PSI,
                           &LAIs};

  LoopGraphOptions GraphOptions{UA.DT, EmitLoopGraphFullText};
  perfograph::BuilderOptions PerfographOptions;
  PerfographOptions.EmitFullText = EmitLoopPerfographFullText;
  SmallVector<LoopSample, 0> Samples = buildLoopSamples(
      LI, SE, Emb, Dim, TTI, &UA, EmitLoopGraphs ? &GraphOptions : nullptr,
      EmitLoopPerfographs ? &PerfographOptions : nullptr);
  // Drop the per-loop infos computed above, as LoopVectorize does, so no
  // later pass reads them after it changed a loop.
  LAIs.clear();
  // addUnrollFeatures put the loops into loop-simplify + LCSSA form,
  // updating only these analyses (as LoopSimplifyPass / LCSSAPass do).
  PreservedAnalyses PA;
  PA.preserve<DominatorTreeAnalysis>();
  PA.preserve<LoopAnalysis>();
  PA.preserve<ScalarEvolutionAnalysis>();
  if (Samples.empty())
    return PA;

  if (std::error_code EC = sys::fs::create_directories(Dir)) {
    F.getContext().emitError("LoopSamplePrinterPass: cannot create '" + Dir +
                             "': " + EC.message());
    return PA;
  }

  // One file per compilation (never a shared append across concurrent
  // compiler invocations): named by the module's source filename hash plus
  // this process's pid, so every function in this module appends to the
  // same file while a different process gets a different one.
  StringRef SourceFile = F.getParent()->getSourceFileName();
  std::string OutName =
      (Twine(utohexstr(static_cast<uint64_t>(hash_value(SourceFile)))) + "-" +
       Twine(sys::Process::getProcessId()) + ".jsonl")
          .str();
  SmallString<256> OutPath(Dir);
  sys::path::append(OutPath, OutName);
  std::error_code MEC;
  raw_fd_ostream Out(OutPath, MEC, sys::fs::OF_Append | sys::fs::OF_Text);
  if (MEC) {
    F.getContext().emitError("LoopSamplePrinterPass: cannot open '" +
                             OutPath + "': " + MEC.message());
    return PA;
  }

  for (const LoopSample &Sample : Samples) {
    Out << "{\"schema_version\":1,\"source_filename\":";
    writeJSONString(Out, SourceFile);
    Out << ",\"function\":";
    writeJSONString(Out, F.getName());
    Out << ",\"hedatu_loop_id\":";
    writeJSONString(Out, Sample.Key.HedatuID);
    Out << ",\"origin_function\":";
    writeJSONString(Out, Sample.Key.OriginFunction);
    Out << ",\"inlined_at\":";
    writeJSONString(Out, Sample.Key.InlinedAt);
    Out << ",\"stamped\":" << (Sample.Key.Stamped ? "true" : "false")
        << ",\"ambiguous\":" << (Sample.Ambiguous ? "true" : "false");

    writeRole(Out, "main_vector", Sample.fragment(FragmentRole::MainVector),
             HaveVocab);
    writeRole(Out, "epilogue_vector",
             Sample.fragment(FragmentRole::EpilogueVector), HaveVocab);
    writeRole(Out, "scalar", Sample.fragment(FragmentRole::Scalar),
             HaveVocab);

    Out << ",\"num_live_in_insts\":" << Sample.NumLiveInInsts
        << ",\"num_live_in_args\":" << Sample.NumLiveInArgs;
    if (HaveVocab) {
      writeEmbedding(Out, "live_in_sum", Sample.LiveInSum);
      Out << ",\"vocab_dim\":" << Dim << ",\"ir2vec_kind\":";
      writeJSONString(Out, KindStr);
    }
    if (EmitLoopFacts)
      writeFacts(Out, Sample, SE);
    if (Sample.Graph)
      writeGraph(Out, *Sample.Graph);
    if (Sample.Perfograph) {
      Out << ",\"perfograph\":";
      perfograph::writeCompactJSON(*Sample.Perfograph, Out);
    }
    Out << "}\n";
  }
  Out.close();

  return PA;
}
