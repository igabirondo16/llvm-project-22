//===- MLLoopUnrollPass3.h -------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS3_H
#define LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS3_H

#include "llvm/IR/PassManager.h"

namespace llvm {

class Function;

/// Single-compile, factor-wise ML loop unroller (hedatu's no-backend
/// fallback model, UNROLL_REVIEW_2026_12_01.md).
///
/// Replaces LoopUnrollPass at its pipeline slot. For every source loop
/// whose trip count is not a compile-time constant (the scope the model was
/// trained on), it flattens the loop's samples (hedatu::buildLoopSamples)
/// into the training columns named by -ml-loop-unroll3-features-path,
/// exactly like hedatu's ir_extractor/bundles.py does, scores LUF 1, 2, 4,
/// 8 and 16 with one ONNX call (input "features" [rows, F], output "gain"
/// [rows], predicted log speedup over -O3), and unrolls with the best LUF
/// only when its gain exceeds the margin. A chosen LUF is applied the way
/// the training labels were measured: the pragma's llvm.loop.unroll.count
/// on every fragment loop, then LoopUnrollPass's own tryToUnrollLoop. Every
/// other loop, and every loop the model leaves at -O3, goes through
/// tryToUnrollLoop unchanged, as with plain -O3.
class MLLoopUnrollPass3 : public PassInfoMixin<MLLoopUnrollPass3> {
public:
  MLLoopUnrollPass3() = default;

  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_MLLOOPUNROLLPASS3_H
