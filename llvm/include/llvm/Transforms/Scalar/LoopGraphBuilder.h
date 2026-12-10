//===- LoopGraphBuilder.h -------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Builds a ProGraML-style program graph (Cummins et al., ICML 2021) for one
// *source* loop: the IR loops that implement it (main-vector / epilogue-vector
// / scalar-remainder fragments, see LoopSampleBuilder.h) plus the glue blocks
// LoopVectorize wires them together with (min-iters / runtime checks,
// vector.ph, middle.block, scalar.ph, ...). The glue matters: it is where the
// vector loop's final induction value and partial reductions flow into the
// scalar remainder's resume phis, so a graph of the fragments alone would show
// the remainder starting from scratch.
//
// The graph follows ProGraML's construction -- one node per instruction,
// control edges in block order and to each successor's first instruction, one
// VARIABLE node per use of an instruction result, constants deduplicated,
// data edges carrying the operand position -- adapted to a loop region:
//
//  * Live-ins (arguments and values defined outside the region) become one
//    deduplicated VARIABLE node each, with no producer.
//  * Every control edge leaving the region goes to a single EXIT node, and
//    every region value used outside the region gets a live-out VARIABLE node
//    feeding EXIT.
//  * Control edges into a block that dominates their source (loop back edges)
//    are their own flow, Back.
//  * There are no call edges: a loop graph has no callee bodies. A call's
//    token names its intrinsic instead (`call llvm.fmuladd`).
//
// Node tokens are a closed vocabulary defined from LLVM itself (opcodes,
// compare predicates, intrinsic names and canonical types -- see
// instructionToken/typeToken), so it needs no corpus pass and does not drift
// with the training set. With opaque pointers a pointer is just `ptr`, so the
// pointee type ProGraML's typed-pointer tokens carried is put back on the
// instructions that access memory: `load float`, `store <4 x float>`,
// `getelementptr i32`.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_LOOPGRAPHBUILDER_H
#define LLVM_TRANSFORMS_SCALAR_LOOPGRAPHBUILDER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/Compiler.h"
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace llvm {

class DominatorTree;
class Instruction;
class Loop;
class LoopInfo;
class Type;

namespace hedatu {

enum class GraphNodeKind : uint8_t { Instruction, Variable, Constant, Exit };

enum class GraphEdgeFlow : uint8_t { Control, Data, Back };

/// Which part of the source loop a node belongs to. The first three values
/// equal hedatu::FragmentRole's, so a fragment's role converts by value.
/// Glue is a vectorizer-inserted block between fragments; External is a
/// live-in, a constant or the EXIT node -- nothing executed in the region.
enum class GraphRole : uint8_t {
  MainVector,
  EpilogueVector,
  Scalar,
  Glue,
  External
};

struct GraphEdge {
  GraphEdgeFlow Flow;
  uint32_t Source;
  uint32_t Target;
  /// Control: successor index (0 within a block). Data: operand index of the
  /// consumer (0 into a variable node or EXIT).
  uint32_t Position;
};

/// Column-wise node table plus an edge list. Node I is
/// (Kind[I], Text[I], Role[I]); Text is the vocabulary token.
struct LoopGraph {
  std::vector<GraphNodeKind> Kind;
  std::vector<std::string> Text;
  std::vector<GraphRole> Role;
  /// The node's printed IR, for inspection and vocabulary experiments; empty
  /// unless built WithFullText.
  std::vector<std::string> FullText;
  std::vector<GraphEdge> Edges;
  unsigned NumRegionBlocks = 0;
  unsigned NumGlueBlocks = 0;

  size_t numNodes() const { return Kind.size(); }
};

/// One IR loop of a source loop, with the role it plays.
struct GraphFragment {
  const Loop *L;
  GraphRole Role;
};

/// Builds the graph of the region spanned by \p Fragments: their blocks, plus
/// -- when there are several -- every block outside them that sits at their
/// parent loop's level, is dominated by the nearest common dominator of their
/// headers, and reaches one of their headers without going back past that
/// dominator. That is exactly the vectorizer's glue: the checks and
/// vector.ph before the first fragment and the middle/resume blocks between
/// fragments, but not the code after the loop or around an enclosing loop.
///
/// Read-only: the IR is not modified. Node and edge order depend only on
/// the IR (block layout order, then instruction and operand order), never on
/// pointer values, so the same IR always gives the same graph.
LLVM_ABI LoopGraph buildLoopGraph(ArrayRef<GraphFragment> Fragments,
                                  const LoopInfo &LI, const DominatorTree &DT,
                                  bool WithFullText = false);

/// The vocabulary token of a value of type \p T: `iN`, the floating-point
/// type's name, `ptr` for any address space, `<N x T>` / `<vscale x N x T>`
/// for vectors (the width is the vectorization factor, so it is kept),
/// `[* x T]` for arrays (the length is dropped), `struct`, `fn`, or LLVM's
/// own spelling for anything else.
LLVM_ABI std::string typeToken(const Type *T);

/// The vocabulary token of an instruction node: its opcode, refined where
/// the opcode alone hides what matters -- `icmp slt`, `fcmp olt`,
/// `call llvm.smax` (any other call is just `call`), and the accessed type
/// on `load`/`store`/`getelementptr`.
LLVM_ABI std::string instructionToken(const Instruction &I);

} // namespace hedatu
} // namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_LOOPGRAPHBUILDER_H
