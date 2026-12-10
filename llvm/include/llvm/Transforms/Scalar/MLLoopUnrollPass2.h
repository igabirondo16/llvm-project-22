//===- MLLoopUnrollPass2.h -------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS2_H
#define LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS2_H

#include "llvm/IR/PassManager.h"

namespace llvm {

class Function;

/// Two-stage ML-driven loop unroll pass: a binary gate (WINNER vs
/// NOT_WINNER -- does unrolling this source loop at all beat the compiler's
/// own default heuristic?) feeding a 7-way picker (which of {1, 2, 4, 8, 16,
/// 32, 64} to unroll by, consulted only when the gate says WINNER).
///
/// Unlike MLLoopUnrollPass (one unified model, a model-chosen factor 1 or an
/// unavailable decision leaves the loop exactly as found, with no
/// fallback), this pass falls back to LoopUnrollPass's own cost-model
/// heuristic -- via the exact per-loop entry point LoopUnrollPass::run()
/// itself calls, tryToUnrollLoop() (LoopUnrollPass.h) -- whenever it does
/// NOT apply a real ML-chosen factor: the gate says NOT_WINNER, or the gate
/// says WINNER but the picker's own argmax is factor 1. This makes the ML
/// path strictly additive over the default pipeline instead of a full
/// replacement of it for the loops it does not confidently override.
///
/// It is a function pass (not a loop pass) so it can access
/// IR2VecVocabAnalysis (a module analysis) and Function/Module-level
/// analyses, mirroring LoopUnrollPass's and MLLoopUnrollPass's own
/// rationale.
///
/// Requires LLVM to be built with LLVM_HAVE_ONNXRUNTIME, and requires the
/// IR2Vec vocabulary to already be computed by the time this pass runs
/// (e.g. via `require<ir2vec-vocab>` earlier in the same `-passes=`
/// pipeline). See llvm/docs/MLGO.rst for setup instructions.
class MLLoopUnrollPass2 : public PassInfoMixin<MLLoopUnrollPass2> {
public:
  MLLoopUnrollPass2() = default;

  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS2_H
