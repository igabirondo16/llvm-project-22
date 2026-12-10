//===- MLLoopUnrollPass.h --------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS_H
#define LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS_H

#include "llvm/IR/PassManager.h"

namespace llvm {

class Function;

/// ML-driven loop unroll pass: one model, consulted once per source loop.
///
/// The model is a 7-way classifier over the loop's IR2Vec embedding, picking
/// which of {1, 2, 4, 8, 16, 32, 64} to unroll by (argmax over its logits;
/// factor 1 is a real class -- "don't unroll" -- not a sentinel) -- expects
/// one input named "embedding" ([1, Dim] float) and one output named
/// "logits" ([1, 7] float). A source loop whose chosen factor is 1 is left
/// untouched; every other IR loop in that source loop's group is unrolled by
/// the chosen factor via UnrollLoop.
///
/// Loops for which no decision can be made at all (model unavailable,
/// vocabulary unavailable, no innermost loops, etc.) are left untouched for
/// the whole function.
///
/// It is a function pass (not a loop pass) so it can access
/// IR2VecVocabAnalysis (a module analysis) and Function/Module-level
/// analyses, mirroring LoopUnrollPass's rationale (see LoopUnrollPass.h).
///
/// Requires LLVM to be built with LLVM_HAVE_ONNXRUNTIME, and requires the
/// IR2Vec vocabulary to already be computed by the time this pass runs
/// (e.g. via `require<ir2vec-vocab>` earlier in the same `-passes=`
/// pipeline). See llvm/docs/MLGO.rst for setup instructions.
class MLLoopUnrollPass : public PassInfoMixin<MLLoopUnrollPass> {
public:
  MLLoopUnrollPass() = default;

  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS_H
