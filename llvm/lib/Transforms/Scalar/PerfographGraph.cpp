#include "llvm/Transforms/Scalar/Perfograph/Graph.h"

#include <cassert>

using namespace perfograph;

int32_t Graph::addBlock(BlockInfo Block) {
  Blocks.push_back(std::move(Block));
  return static_cast<int32_t>(Blocks.size() - 1);
}

uint32_t Graph::addNode(NodeKind Kind, std::string Text, std::string FullText,
                        int32_t Block, std::optional<std::string> Value) {
  assert(Block >= -1 && Block < static_cast<int32_t>(Blocks.size()) &&
         "unknown block");
  assert((!Value || Kind == NodeKind::Constant ||
          Kind == NodeKind::Aggregate) &&
         "only constants and aggregates carry a value");
  uint32_t Id = static_cast<uint32_t>(Nodes.size());
  Nodes.push_back({Id, Kind, std::move(Text), std::move(FullText), Block,
                   std::move(Value)});
  return Id;
}

void Graph::addEdge(uint32_t Source, uint32_t Target, EdgeFlow Flow,
                    uint32_t Position) {
  assert(Source < Nodes.size() && Target < Nodes.size() && "dangling edge");
  Edges.push_back({Source, Target, Flow, Position});
}

void Graph::setVectorWidth(uint32_t Id, uint32_t Width) {
  assert(Id < Nodes.size() && "unknown node");
  assert((Nodes[Id].Kind == NodeKind::Variable ||
          Nodes[Id].Kind == NodeKind::Constant) &&
         "only values have a vector width");
  Nodes[Id].VectorWidth = Width;
}

const char *perfograph::toString(NodeKind Kind) {
  switch (Kind) {
  case NodeKind::Instruction:
    return "instruction";
  case NodeKind::Variable:
    return "variable";
  case NodeKind::Constant:
    return "constant";
  case NodeKind::Callee:
    return "callee";
  case NodeKind::Aggregate:
    return "aggregate";
  case NodeKind::Scev:
    return "scev";
  }
  return "unknown";
}

const char *perfograph::toString(EdgeFlow Flow) {
  switch (Flow) {
  case EdgeFlow::Control:
    return "control";
  case EdgeFlow::Data:
    return "data";
  case EdgeFlow::Call:
    return "call";
  case EdgeFlow::Memory:
    return "memory";
  case EdgeFlow::Type:
    return "type";
  case EdgeFlow::Scev:
    return "scev";
  }
  return "unknown";
}
