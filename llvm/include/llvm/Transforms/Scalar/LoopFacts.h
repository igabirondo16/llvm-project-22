//===- LoopFacts.h - Per-variable facts of one source loop -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What the optimizer knows about each source variable of one source loop at
// the LoopUnrollPass slot, mapped back to source names through debug info
// (needs -g; -gline-tables-only has no variables). Used by hedatu's
// benchmark generator to rebuild the loop's context: which values are
// constants, which variables live in memory, which are needed after the
// loop, and which objects the loop writes. See LoopSamplePrinterPass.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_LOOPFACTS_H
#define LLVM_TRANSFORMS_SCALAR_LOOPFACTS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/Compiler.h"
#include <optional>
#include <string>
#include <vector>

namespace llvm {

class Function;
class Loop;
class ScalarEvolution;

namespace hedatu {

/// Facts about one source variable (a local, parameter, file-level global or
/// function-static) of the source loop.
struct VariableFacts {
  std::string Name;
  /// "local", "param", "global" (file level) or "static" (function static).
  std::string Kind;
  /// Declaration line, to tell same-named variables apart.
  unsigned Line = 0;
  /// The single constant value every location of the variable outside the
  /// loop holds (a literal, or a value ScalarEvolution proves constant),
  /// printed as a JSON number; empty when not constant.
  std::string Constant;
  /// A `constant` global: a read-only table.
  bool ConstantMemory = false;
  /// Lives in memory in the loop: an alloca that survived, or a global the
  /// loop still loads or stores.
  bool InMemory = false;
  /// The loop stores into the object (array element, *p, field): the
  /// object is the variable itself, or the pointee of a pointer variable.
  bool Written = false;
  /// The variable gets a new value inside the loop (a debug location of it
  /// in the loop body).
  bool Assigned = false;
  /// A value the variable holds inside the loop is used after the loop.
  /// Unknown (nullopt) when no location of it survives in the loop body.
  std::optional<bool> LiveOut;
};

/// Computes the facts of every variable of the source loop made of
/// \p Fragments (its vector body, epilogue and scalar remainder IR loops):
/// the locals and parameters of the function the loop was written in --
/// the same inlined instance the loop belongs to -- and the globals the
/// loop accesses. Read-only. Empty without variable debug info.
LLVM_ABI std::vector<VariableFacts>
computeLoopFacts(ArrayRef<Loop *> Fragments, ScalarEvolution &SE);

} // namespace hedatu
} // namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_LOOPFACTS_H
