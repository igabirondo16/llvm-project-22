//===- LoopIDStamper.h -----------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Stamps every loop with an optimization-stable identity, for building
// loop-unroll training data. See LoopIDStamperPass.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_LOOPIDSTAMPER_H
#define LLVM_TRANSFORMS_SCALAR_LOOPIDSTAMPER_H

#include "llvm/ADT/StringRef.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Support/CommandLine.h"
#include <optional>

namespace llvm {

class Function;
class Loop;

/// Command-line knob (`-stamp-loop-ids`). When set, LoopIDStamperPass is
/// inserted very early in the -O1+ pipeline -- before the inliner and any
/// loop transform -- so every loop is tagged with its pre-inline source
/// location while that location is still pristine. Declared here so the
/// pipeline builder can consult it without a second, redundant option.
extern cl::opt<bool> StampLoopIDs;

/// The MDString key of the tuple LoopIDStamperPass appends to a loop's
/// `!llvm.loop` metadata node:
///
///   !{!"hedatu.loop.id", !"<file>:<line>:<col>", !"<origin function>",
///     i64 <serial>}
///
/// `<file>:<line>:<col>` is the loop header's source location captured
/// before inlining / loop transforms ran; `<origin function>` is the name
/// of the function the loop was stamped in, so two template/macro
/// instantiations sharing a file:line:col -- and later split apart by
/// inlining -- can still be told apart; `<serial>` is a per-function
/// running index that just keeps two headerless (line-0) loops from
/// uniquing onto the same node.
constexpr StringRef HedatuLoopIDKey = "hedatu.loop.id";

/// Appends the `hedatu.loop.id` tuple (see HedatuLoopIDKey) to every loop
/// of \p F, so a later join can follow a loop through the optimizer by
/// identity instead of by its debug line -- which the inliner, loop
/// fusion/interchange/distribution and full unrolling routinely move,
/// zero out, or relocate into another function.
///
/// `!llvm.loop` metadata is append-only in LLVM and is carried verbatim
/// through rotate / unroll / vectorize / fuse / distribute / unswitch (the
/// same mechanism that keeps `llvm.loop.unroll.disable` alive), so the
/// tuple survives to the LoopUnrollPass point where the training features
/// are read. The pass is metadata-only: it preserves all analyses.
class LoopIDStamperPass : public PassInfoMixin<LoopIDStamperPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);

  static bool isRequired() { return true; }
};

/// If \p L carries a `hedatu.loop.id` tuple in its current `!llvm.loop`
/// node, returns its `<file>:<line>:<col>` string; an empty StringRef
/// otherwise. The returned StringRef is owned by the MDString and lives as
/// long as the LLVMContext.
StringRef getHedatuLoopID(const Loop &L);

/// If \p L carries a `hedatu.loop.id` tuple in its current `!llvm.loop`
/// node, returns the name of the function it was stamped in (its
/// pre-inline origin); an empty StringRef otherwise. The returned
/// StringRef is owned by the MDString and lives as long as the
/// LLVMContext.
StringRef getHedatuLoopOrigin(const Loop &L);

/// Role tags LoopVectorize stamps (via setHedatuLoopRole, gated on
/// StampLoopIDs) under the `hedatu.loop.role` key onto the loops it
/// creates, so a later pass knows exactly which fragment of the original
/// loop each one is instead of guessing from the IR.
constexpr StringRef HedatuLoopRoleKey = "hedatu.loop.role";
constexpr StringRef HedatuLoopRoleMainVector = "main-vector";
constexpr StringRef HedatuLoopRoleEpilogueVector = "epilogue-vector";
constexpr StringRef HedatuLoopRoleScalarRemainder = "scalar-remainder";

/// Keys of the `hedatu.loop.vf` / `hedatu.loop.vf.scalable` /
/// `hedatu.loop.ic` tuples LoopVectorize stamps on `main-vector` and
/// `epilogue-vector` loops alongside their role: the known-min vectorization
/// factor, whether that VF is scalable, and the interleave count it was
/// vectorized with. Not stamped on `scalar-remainder` loops.
constexpr StringRef HedatuLoopVFKey = "hedatu.loop.vf";
constexpr StringRef HedatuLoopVFScalableKey = "hedatu.loop.vf.scalable";
constexpr StringRef HedatuLoopICKey = "hedatu.loop.ic";

/// Sets \p L's `hedatu.loop.role` (see HedatuLoopRoleKey) to \p Role,
/// replacing any hedatu.loop.role/vf/vf.scalable/ic operands \p L already
/// carries rather than duplicating them; every other operand, including
/// the `hedatu.loop.id` tuple, is preserved unchanged. \p VF and \p IC are
/// stamped as `hedatu.loop.vf` (+ `hedatu.loop.vf.scalable`, from
/// \p VFScalable) and `hedatu.loop.ic` only when present -- pass
/// std::nullopt for both on a loop with no vectorization factor of its own
/// (e.g. a `scalar-remainder`). Keeps the loop ID a distinct, self-
/// referencing node.
void setHedatuLoopRole(Loop &L, StringRef Role,
                       std::optional<unsigned> VF = std::nullopt,
                       bool VFScalable = false,
                       std::optional<unsigned> IC = std::nullopt);

/// If \p L carries a `hedatu.loop.role` tuple, returns it; an empty
/// StringRef otherwise.
StringRef getHedatuLoopRole(const Loop &L);

/// If \p L carries a `hedatu.loop.vf` tuple, returns its value; std::nullopt
/// otherwise.
std::optional<unsigned> getHedatuLoopVF(const Loop &L);

/// If \p L carries a `hedatu.loop.ic` tuple, returns its value; std::nullopt
/// otherwise.
std::optional<unsigned> getHedatuLoopIC(const Loop &L);

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_LOOPIDSTAMPER_H
