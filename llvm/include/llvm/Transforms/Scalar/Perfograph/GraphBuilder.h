//===- GraphBuilder.h - Build a program graph from LLVM IR ------*- C++ -*-===//
//
// Builds the graph for a function or for a single loop. Each representation
// layer is gated by a flag in BuilderOptions so layers can be inspected and
// ablated one at a time.
//
// Layer 1 (always on): ProGraML-style core.
//   - Instruction nodes, control edges in program order and along CFG edges.
//   - One Variable node per SSA value; data edges def -> use.
//   - One Constant node per constant use.
//   - Callee nodes and call edges.
//
// Layer 2 (StoreAddressEdges): store -> address.
//   - Memory edge from each store to the node of its pointer operand,
//     marking that the memory behind that pointer is modified. A separate
//     edge type (PERFOGRAPH uses a data edge) so it is not confused with the
//     def edge instruction -> result.
//
// Layer 3 (ConstantValues): numeric values of constants.
//   - Integer and floating-point constants, and vector splats of them, carry
//     their value (Node::Value). Integers are signed decimal (i1 as 0/1),
//     floats the shortest decimal that round-trips. Other constants (null,
//     poison, undef, non-splat vectors, constant expressions) carry none.
//
// Layer 4 (AggregateTypes): array and vector shapes.
//   - One Aggregate node per distinct array/vector type, shared across the
//     graph; nested types form a chain of type edges inner -> outer.
//   - The outermost node gets a type edge to each node with that shape: GEP
//     (source element type), alloca (allocated type), global (value type),
//     and variables/constants whose own type is an array.
//   - Text is the shape without lengths ("[x [x double]]", "<vscale x
//     float>"); the length goes in Node::Value. Struct elements are "struct".
//   - Variables/constants of vector type get no chain: their text drops the
//     width ("<x double>") and the width goes in Node::VectorWidth.
//
// Layer 5 (LoopFeatures): loop structure and metadata, loop graphs only.
//   - Each block records whether it is the loop's header, a latch or an
//     exiting block, and how many subloops contain it (BlockInfo::Role).
//   - The loop's unroll-related metadata (LoopSummary::Hints): vectorized,
//     unroll disable/enable/full/runtime-disable, pragma unroll count.
//
// Layer 6 (ScalarEvolution): trip count and recurrences as SCEV expression
// graphs, loop graphs only, when a ScalarEvolution is passed.
//   - One Scev node per distinct expression ("addrec", "add", "mul", "udiv",
//     "zext", "smax"...), with scev edges operand -> expression, position =
//     operand index. Shared subexpressions appear once. Leaves reuse the
//     graph's nodes: SCEV constants are constant nodes (one per use, with
//     their value), SCEVUnknowns are the variable of their IR value, so a
//     symbolic stride or bound links to e.g. the %n or %stride node.
//   - Each integer/pointer variable that is a recurrence of the loop gets a
//     scev edge from its "addrec" node: induction variables, and addresses
//     whose step is the stride in bytes. Recurrences of enclosing loops in
//     operands are "addrec.outer".
//   - A "trip" node with operands: 0 = backedge-taken count expression (if
//     computable), 1 = constant max trip count, 2 = trip multiple (if > 1);
//     it has a scev edge to the terminator of each exiting block.
//   - Expressions deeper than a fixed limit are cut with a "[complex]" leaf.
//   - LoopSummary::Trip repeats the numbers, for inspection.
//
// Layer 7 (Predicates): instruction text keeps the icmp predicate, so
// "icmp slt" and "icmp eq" are different tokens instead of both "icmp".
//
// Loop scope: the graph covers the loop's blocks, nested loops included.
//   - Values defined outside the loop become Variable nodes without a def.
//   - CFG edges leaving the loop end in one "[exit]" node per exit block.
//   - The preheader -> header edge and uses outside the loop are dropped.
//
// Source-loop scope: one graph for all the innermost IR loops a source loop
// became (vector body, scalar remainder, epilogue vector loop...), which a
// source-level unroll factor applies to together. They are recognised by
// sharing the source loop's start location, so the IR needs debug locations
// (-gline-tables-only, which does not change code generation).
//   - The graph covers those loops' blocks and the blocks between them
//     (middle.block, scalar.ph...), not the checks before the first one.
//   - Layers 5 and 6 are per IR loop: each block's role names its loop, and
//     each loop has its own hints, trip node and recurrences.
//
//===----------------------------------------------------------------------===//

#ifndef PERFOGRAPH_GRAPHBUILDER_H
#define PERFOGRAPH_GRAPHBUILDER_H

#include "llvm/Transforms/Scalar/Perfograph/Graph.h"

#include <vector>

namespace llvm {
class Function;
class Loop;
class LoopInfo;
class ScalarEvolution;
} // namespace llvm

namespace perfograph {

// An IR loop and its position in LoopInfo preorder, which the builder
// records in the graph's LoopSummary but cannot compute from the loop alone.
struct LoopRef {
  const llvm::Loop *L;
  uint32_t Index;
};

// The innermost loops of LI grouped by source loop (same start location),
// each group in program order. Loops without a start location are their own
// group. Groups are in program order of their first loop.
std::vector<std::vector<LoopRef>>
groupInnermostBySourceLoop(const llvm::LoopInfo &LI);

struct BuilderOptions {
  // Fill Node::FullText with the printed IR. Useful for inspection; costs
  // time and memory, so the in-pipeline pass may turn it off.
  bool EmitFullText = true;
  // Layer 2: memory edge store -> pointer operand.
  bool StoreAddressEdges = true;
  // Layer 3: numeric value on constant nodes.
  bool ConstantValues = true;
  // Layer 4: aggregate type chains.
  bool AggregateTypes = true;
  // Layer 5: block roles and loop metadata in loop graphs.
  bool LoopFeatures = true;
  // Layer 6: ScalarEvolution trip counts and recurrences in loop graphs.
  bool ScalarEvolution = true;
  // Layer 7: icmp predicate in the instruction text.
  bool Predicates = true;
};

class GraphBuilder {
public:
  explicit GraphBuilder(BuilderOptions Opts = {}) : Opts(Opts) {}

  Graph build(const llvm::Function &F) const;
  // One IR loop. Layer 6 needs SE; without it the layer is skipped.
  Graph build(LoopRef Loop, llvm::ScalarEvolution *SE = nullptr) const;
  // The IR loops of one source loop (a group from
  // groupInnermostBySourceLoop), merged into one graph with the blocks
  // between them. LI finds those blocks.
  Graph build(const std::vector<LoopRef> &Loops, const llvm::LoopInfo &LI,
              llvm::ScalarEvolution *SE = nullptr) const;

private:
  BuilderOptions Opts;
};

} // namespace perfograph

#endif // PERFOGRAPH_GRAPHBUILDER_H
