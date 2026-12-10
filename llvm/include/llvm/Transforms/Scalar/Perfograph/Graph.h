//===- Graph.h - Program graph data structures ------------------*- C++ -*-===//
//
// Plain, LLVM-independent graph container produced by GraphBuilder and
// consumed by the writers. Kept free of llvm::Value pointers so it can be
// serialized, copied, or handed to an inference runtime without the IR alive.
//
//===----------------------------------------------------------------------===//

#ifndef PERFOGRAPH_GRAPH_H
#define PERFOGRAPH_GRAPH_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace perfograph {

enum class NodeKind : uint8_t {
  Instruction, // One per IR instruction. text = opcode name. In loop graphs
               // also one "[exit]" node per exit block.
  Variable,    // One per SSA value (instruction result, argument, global,
               // or live-in value defined outside the scope). text = type.
  Constant,    // One per constant *use*. text = type.
  Callee,      // One per distinct called function. text = callee identity.
  Aggregate,   // Layer 4: one per distinct array/vector type, chained per
               // dimension. text = shape without lengths ("[x double]"),
               // value = length of this dimension.
  Scev,        // Layer 6: one per distinct ScalarEvolution expression the
               // graph needs. text = operator ("addrec", "mul", "zext"...),
               // or "trip" for the loop's trip count node.
};

enum class EdgeFlow : uint8_t {
  Control, // Instruction -> instruction (program order / CFG successors).
  Data,    // Def/use: instruction -> its result, operand -> instruction.
  Call,    // Call instruction -> callee node.
  Memory,  // Store -> its address operand: memory there is modified.
  Type,    // Aggregate -> enclosing aggregate (inner to outer dimension), and
           // outermost aggregate -> node that has that shape.
  Scev,    // Layer 6: operand -> SCEV expression (position = operand index),
           // recurrence -> the variable it describes, and trip -> the
           // loop's exiting branches.
};

struct Node {
  uint32_t Id;
  NodeKind Kind;
  std::string Text;     // Short token fed to the embedding vocabulary.
  std::string FullText; // Printed IR, for debugging and inspection.
  int32_t Block;        // Index into Graph::blocks(), -1 if none.
  // Numeric feature as a canonical decimal string, for the digit embedding.
  //   Constant (layer 3): signed integer, or shortest round-trip float such
  //     as "0.2", "1e+20"; empty for non-numeric constants.
  //   Aggregate (layer 4): length of the dimension (minimum for scalable).
  // Empty for all other nodes.
  std::optional<std::string> Value;
  // Layer 4: number of lanes of a vector-typed variable or constant (known
  // minimum for scalable vectors, whose text starts with "<vscale x").
  std::optional<uint32_t> VectorWidth;
};

struct Edge {
  uint32_t Source;
  uint32_t Target;
  EdgeFlow Flow;
  uint32_t Position; // Operand index (data) or successor index (control).
};

// Layer 5: role of a block in the IR loops a loop graph was built from.
struct LoopRole {
  int32_t Loop = -1;    // Index into Graph::loops() of the IR loop holding
                        // the block; -1 for blocks between the loops.
  bool Header = false;  // The following refer to that IR loop.
  bool Latch = false;
  bool Exiting = false; // Has a successor outside its loop.
  uint32_t Nesting = 0; // Subloops of its loop that contain the block;
                        // 0 = directly in it.
};

struct BlockInfo {
  std::string Name; // Printed operand: "%for.body", or "%5" when unnamed.
  std::optional<LoopRole> Role; // Layer 5, loop graphs only.
};

// Layer 5: loop metadata that steers LoopUnrollPass, left by the vectorizer
// or by user pragmas.
struct LoopHints {
  bool Vectorized = false;             // llvm.loop.isvectorized
  bool UnrollDisable = false;          // llvm.loop.unroll.disable
  bool UnrollEnable = false;           // llvm.loop.unroll.enable
  bool UnrollFull = false;             // llvm.loop.unroll.full
  bool UnrollRuntimeDisable = false;   // llvm.loop.unroll.runtime.disable
  std::optional<uint32_t> UnrollCount; // llvm.loop.unroll.count
};

// Layer 6: the loop's trip count as ScalarEvolution sees it. The graph holds
// the same information as "trip" and SCEV nodes; this summary is for
// inspecting graphs and matching them with labels.
struct TripInfo {
  std::optional<uint32_t> Exact; // Constant trip count.
  std::optional<uint32_t> Max;   // Constant upper bound on the trip count.
  uint32_t Multiple = 1;         // Trip count is a multiple of this.
  std::string BackedgeTaken;     // Printed SCEV of the backedge-taken
                                 // count, "***COULDNOTCOMPUTE***" if unknown.
};

// Where a source-loop graph comes from: the loop's start in the source.
struct SourceLocation {
  std::string File;
  uint32_t Line = 0;
  uint32_t Column = 0;
};

// One IR loop a loop graph was built from.
struct LoopSummary {
  uint32_t Index = 0;  // Position in LoopInfo preorder.
  uint32_t Depth = 0;  // 1 = outermost.
  std::string Header;  // Header block as printed operand, e.g. "%for.body".
  bool Innermost = false;
  std::optional<LoopHints> Hints; // Layer 5.
  std::optional<TripInfo> Trip;   // Layer 6.
};

// Nodes, edges and blocks can only be added through addNode/addEdge/addBlock,
// which keep three invariants: nodes()[I].Id == I, every edge refers to
// existing nodes, and every node's Block is -1 or an existing block.
class Graph {
public:
  explicit Graph(std::string Name = {}) : Name(std::move(Name)) {}

  // Name of the function the graph was built from.
  const std::string &name() const { return Name; }

  // IR loops the graph covers: one for an IR-loop graph, all the loops one
  // source loop became for a source-loop graph (e.g. vector body and scalar
  // remainder, in program order), none for a function graph.
  const std::vector<LoopSummary> &loops() const { return Loops; }
  void addLoop(LoopSummary Summary) { Loops.push_back(std::move(Summary)); }

  // Source loop of a source-loop graph, when the IR has debug locations.
  const std::optional<SourceLocation> &source() const { return Source; }
  void setSource(SourceLocation Loc) { Source = std::move(Loc); }

  const std::vector<Node> &nodes() const { return Nodes; }
  const std::vector<Edge> &edges() const { return Edges; }
  // Basic blocks covered, indexed by Node::Block.
  const std::vector<BlockInfo> &blocks() const { return Blocks; }

  int32_t addBlock(BlockInfo Block);
  uint32_t addNode(NodeKind Kind, std::string Text, std::string FullText,
                   int32_t Block, std::optional<std::string> Value = {});
  void addEdge(uint32_t Source, uint32_t Target, EdgeFlow Flow,
               uint32_t Position = 0);
  // Only for Variable and Constant nodes.
  void setVectorWidth(uint32_t Id, uint32_t Width);

private:
  std::string Name;
  std::vector<LoopSummary> Loops;
  std::optional<SourceLocation> Source;
  std::vector<Node> Nodes;
  std::vector<Edge> Edges;
  std::vector<BlockInfo> Blocks;
};

const char *toString(NodeKind Kind);
const char *toString(EdgeFlow Flow);

} // namespace perfograph

#endif // PERFOGRAPH_GRAPH_H
