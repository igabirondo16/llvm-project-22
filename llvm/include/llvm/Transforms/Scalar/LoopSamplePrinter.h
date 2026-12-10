//===- LoopSamplePrinter.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_LOOPSAMPLEPRINTER_H
#define LLVM_TRANSFORMS_SCALAR_LOOPSAMPLEPRINTER_H

#include "llvm/IR/PassManager.h"
#include "llvm/Support/CommandLine.h"
#include <string>

namespace llvm {

class Function;

/// Command-line knob (`-emit-loop-samples=<dir>`) driving
/// LoopSamplePrinterPass when it is inserted into the default pipeline (see
/// PassBuilder::addVectorPasses). Empty = disabled. Declared here so the
/// pipeline builder can consult it without a second, redundant option.
extern cl::opt<std::string> EmitLoopSamplesDir;

/// Writes one JSON row per *source* loop (see hedatu::buildLoopSamples) to
/// `<dir>/<hash of the module's source filename>-<pid>.jsonl`, at the point
/// LoopUnrollPass would run -- so every row describes loops as the unroller
/// would see them. One file per compilation (never a shared append), so
/// concurrent compiles never interleave.
///
/// This pass only serializes what buildLoopSamples returns: no feature or
/// embedding computation of its own. Each row carries the group's identity
/// (`hedatu_loop_id`, `origin_function`, `inlined_at`, `stamped`,
/// `ambiguous`), one object per role (`main_vector`/`epilogue_vector`/
/// `scalar`, always present, `"present":false` when that role is empty),
/// and the group's live-ins (`num_live_in_insts`, `num_live_in_args`, plus
/// `live_in_sum`). Needs `-gline-tables-only` for source locations and
/// `-stamp-loop-ids`/`-mllvm`-level LoopVectorize role stamps for a loop to
/// be identified/grouped precisely; without them it still emits a row, keyed
/// on a plain file:line:col fallback (or a synthetic always-unique key if
/// even that is unavailable).
///
/// Per-fragment `body_sum` and group-level `live_in_sum` (plus `vocab_dim`/
/// `ir2vec_kind`) are included only when the IR2Vec vocabulary is
/// available -- `RequireAnalysisPass<IR2VecVocabAnalysis, Module>` earlier
/// in the pipeline (the default pipeline adds this automatically when
/// `-emit-loop-samples` is set) and `-ir2vec-vocab-path` on the command
/// line. Without a vocabulary, every embedding field is simply omitted
/// (feature-only runs need no vocabulary).
class LoopSamplePrinterPass : public PassInfoMixin<LoopSamplePrinterPass> {
  std::string OutputDir;

public:
  explicit LoopSamplePrinterPass(std::string OutputDir = {})
      : OutputDir(std::move(OutputDir)) {}

  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);

  static bool isRequired() { return true; }
};

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_LOOPSAMPLEPRINTER_H
