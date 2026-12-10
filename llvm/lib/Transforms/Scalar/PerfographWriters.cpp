#include "llvm/Transforms/Scalar/Perfograph/Writers.h"

#include "llvm/Support/GraphWriter.h"
#include "llvm/Support/JSON.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <map>
#include <optional>

using namespace llvm;
using namespace perfograph;

namespace {

template <typename T> json::Value optionalJSON(const std::optional<T> &V) {
  return V ? json::Value(*V) : json::Value(nullptr);
}

void writeJSONObject(const Graph &G, raw_ostream &OS, unsigned IndentSize) {
  json::OStream J(OS, IndentSize);
  J.object([&] {
    J.attribute("name", G.name());
    if (const auto &Src = G.source())
      J.attributeObject("source", [&] {
        J.attribute("file", Src->File);
        J.attribute("line", Src->Line);
        J.attribute("column", Src->Column);
      });
    else
      J.attribute("source", nullptr);
    J.attributeArray("loops", [&] {
      for (const LoopSummary &Loop : G.loops())
        J.object([&] {
          J.attribute("index", Loop.Index);
          J.attribute("depth", Loop.Depth);
          J.attribute("header", Loop.Header);
          J.attribute("innermost", Loop.Innermost);
          if (const auto &T = Loop.Trip)
            J.attributeObject("trip", [&] {
              J.attribute("exact", optionalJSON(T->Exact));
              J.attribute("max", optionalJSON(T->Max));
              J.attribute("multiple", T->Multiple);
              J.attribute("backedge_taken", T->BackedgeTaken);
            });
          else
            J.attribute("trip", nullptr);
          if (!Loop.Hints) {
            J.attribute("hints", nullptr);
            return;
          }
          const LoopHints &H = *Loop.Hints;
          J.attributeObject("hints", [&] {
            J.attribute("vectorized", H.Vectorized);
            J.attribute("unroll_disable", H.UnrollDisable);
            J.attribute("unroll_enable", H.UnrollEnable);
            J.attribute("unroll_full", H.UnrollFull);
            J.attribute("unroll_runtime_disable", H.UnrollRuntimeDisable);
            J.attribute("unroll_count", optionalJSON(H.UnrollCount));
          });
        });
    });
    J.attributeArray("blocks", [&] {
      for (const BlockInfo &B : G.blocks())
        J.object([&] {
          J.attribute("name", B.Name);
          if (!B.Role) {
            J.attribute("role", nullptr);
            return;
          }
          J.attributeObject("role", [&] {
            J.attribute("loop", B.Role->Loop);
            J.attribute("header", B.Role->Header);
            J.attribute("latch", B.Role->Latch);
            J.attribute("exiting", B.Role->Exiting);
            J.attribute("nesting", B.Role->Nesting);
          });
        });
    });
    J.attributeArray("nodes", [&] {
      for (const Node &N : G.nodes())
        J.object([&] {
          J.attribute("id", N.Id);
          J.attribute("kind", toString(N.Kind));
          J.attribute("text", N.Text);
          J.attribute("full_text", N.FullText);
          J.attribute("block", N.Block);
          J.attribute("value", N.Value ? json::Value(*N.Value)
                                       : json::Value(nullptr));
          J.attribute("vector_width", optionalJSON(N.VectorWidth));
        });
    });
    J.attributeArray("edges", [&] {
      for (const Edge &E : G.edges())
        J.object([&] {
          J.attribute("source", E.Source);
          J.attribute("target", E.Target);
          J.attribute("flow", toString(E.Flow));
          J.attribute("position", E.Position);
        });
    });
  });
}

} // namespace

void perfograph::writeJSON(const Graph &G, raw_ostream &OS) {
  writeJSONObject(G, OS, /*IndentSize=*/1);
  OS << "\n";
}

void perfograph::writeCompactJSON(const Graph &G, raw_ostream &OS) {
  writeJSONObject(G, OS, /*IndentSize=*/0);
}

namespace {

const char *nodeStyle(NodeKind Kind) {
  switch (Kind) {
  case NodeKind::Instruction:
    return "shape=box, style=filled, fillcolor=\"#3c78d8\", "
           "fontcolor=\"#ffffff\"";
  case NodeKind::Variable:
    return "shape=ellipse, style=filled, fillcolor=\"#f4cccc\", "
           "color=\"#990000\", fontcolor=\"#990000\"";
  case NodeKind::Constant:
    return "shape=diamond, style=filled, fillcolor=\"#e99c9c\", "
           "color=\"#990000\", fontcolor=\"#990000\"";
  case NodeKind::Callee:
    return "shape=box, style=\"rounded,filled\", fillcolor=\"#d9ead3\", "
           "color=\"#65ae4d\", fontcolor=\"#274e13\"";
  case NodeKind::Aggregate:
    return "shape=box, style=\"rounded,filled\", fillcolor=\"#ffffff\", "
           "color=\"#990000\", fontcolor=\"#990000\"";
  case NodeKind::Scev:
    return "shape=hexagon, style=filled, fillcolor=\"#fce5cd\", "
           "color=\"#b45f06\", fontcolor=\"#783f04\"";
  }
  return "";
}

const char *edgeColor(EdgeFlow Flow) {
  switch (Flow) {
  case EdgeFlow::Control:
    return "#345393";
  case EdgeFlow::Data:
    return "#990000";
  case EdgeFlow::Call:
    return "#65ae4d";
  case EdgeFlow::Memory:
    return "#8e44ad";
  case EdgeFlow::Type:
    return "#999999";
  case EdgeFlow::Scev:
    return "#e69138";
  }
  return "#000000";
}

// "%for.body [loop 0 header latch exiting]", plus "nested N" inside
// subloops; "[between loops]" for blocks between the IR loops.
std::string blockLabel(const BlockInfo &B) {
  if (!B.Role)
    return B.Name;
  if (B.Role->Loop < 0)
    return B.Name + " [between loops]";
  std::string Roles = "loop " + std::to_string(B.Role->Loop);
  auto Add = [&](bool On, const char *Name) {
    if (On)
      Roles += Roles.empty() ? Name : std::string(" ") + Name;
  };
  Add(B.Role->Header, "header");
  Add(B.Role->Latch, "latch");
  Add(B.Role->Exiting, "exiting");
  if (B.Role->Nesting)
    Add(true, ("nested " + std::to_string(B.Role->Nesting)).c_str());
  return Roles.empty() ? B.Name : B.Name + " [" + Roles + "]";
}

// " [vectorized, no runtime unroll]"; empty when no hint is set.
std::string hintsLabel(const LoopHints &H) {
  std::string S;
  auto Add = [&](bool On, const std::string &Name) {
    if (On)
      S += S.empty() ? Name : ", " + Name;
  };
  Add(H.Vectorized, "vectorized");
  Add(H.UnrollDisable, "unroll disabled");
  Add(H.UnrollEnable, "unroll enabled");
  Add(H.UnrollFull, "full unroll");
  Add(H.UnrollRuntimeDisable, "no runtime unroll");
  if (H.UnrollCount)
    Add(true, "unroll count " + std::to_string(*H.UnrollCount));
  return S.empty() ? S : " [" + S + "]";
}

std::string nodeLabel(const Node &N) {
  // Valued constants as in the PERFOGRAPH paper: [i64, 100]. Aggregates
  // show their shape and, below it, the length of their dimension.
  std::string Label = N.Text;
  if (N.Value && N.Kind == NodeKind::Aggregate)
    Label = N.Text + "\nlen " + *N.Value;
  else if (N.Value)
    Label = "[" + N.Text + ", " + *N.Value + "]";
  if (N.VectorWidth)
    Label += "\nwidth " + std::to_string(*N.VectorWidth);
  return Label;
}

// Approximate rendered size of a node in inches (14pt monospace, Graphviz
// margins and shapes), used to place nodes without overlapping.
struct Size {
  double W, H;
};

Size estimateSize(const Node &N) {
  size_t Lines = 1, Longest = 0, Cur = 0;
  for (char C : nodeLabel(N)) {
    if (C == '\n') {
      ++Lines;
      Cur = 0;
    } else {
      Longest = std::max(Longest, ++Cur);
    }
  }
  double W = Longest * 0.117 + 0.3, H = Lines * 0.22 + 0.15;
  switch (N.Kind) {
  case NodeKind::Variable:
    W *= 1.25;
    H *= 1.3;
    break;
  case NodeKind::Constant:
    W *= 1.5;
    H *= 1.4;
    break;
  case NodeKind::Scev:
    W *= 1.5;
    break;
  default:
    break;
  }
  return {std::max(W, 0.75), std::max(H, 0.5)};
}

void writeNode(const Node &N, raw_ostream &OS, StringRef Indent,
               std::optional<std::pair<double, double>> Pos) {
  OS << Indent << "n" << N.Id << " [label=\""
     << DOT::EscapeString(nodeLabel(N)) << "\"";
  if (!N.FullText.empty())
    OS << ", tooltip=\"" << DOT::EscapeString(N.FullText) << "\"";
  OS << ", " << nodeStyle(N.Kind);
  if (Pos)
    OS << ", pos=\"" << format("%.3f,%.3f", Pos->first, Pos->second)
       << "!\"";
  OS << "];\n";
}

} // namespace

namespace {

// Horizontal placement around the instruction column.
enum class Column { Left, Middle, Right };

Column columnOf(NodeKind Kind) {
  switch (Kind) {
  case NodeKind::Instruction:
    return Column::Middle;
  case NodeKind::Variable:
    return Column::Left;
  case NodeKind::Constant:
  case NodeKind::Callee:
  case NodeKind::Aggregate:
  case NodeKind::Scev:
    return Column::Right;
  }
  return Column::Right;
}

} // namespace

// Layout, computed here and pinned (neato with fixed positions), so it does
// not depend on Graphviz heuristics:
//   - Instructions form one column, one row each, in program order; blocks
//     are stacked in block-index order, each in a dashed box.
//   - Every other node shares a row with an instruction: result variables
//     with their definition, everything else with its first user.
//   - Within a row, variables are stacked to the left of the instruction
//     (the result closest), constants, aggregates, callees and SCEV
//     expressions to the right.
//   - [exit] nodes go below the last block. Graphviz only routes the edges.
void perfograph::writeDOT(const Graph &G, raw_ostream &OS) {
  const std::vector<Node> &Nodes = G.nodes();

  // Row of each instruction: program-order position, by block then node id.
  std::map<int32_t, std::vector<uint32_t>> BlockInsts;
  for (const Node &N : Nodes)
    if (N.Kind == NodeKind::Instruction && N.Block >= 0)
      BlockInsts[N.Block].push_back(N.Id);
  std::vector<int64_t> Row(Nodes.size(), -1);
  std::vector<uint32_t> RowInst;
  for (const auto &[Block, Insts] : BlockInsts)
    for (uint32_t Id : Insts) {
      Row[Id] = RowInst.size();
      RowInst.push_back(Id);
    }

  // Result variables share the row of their defining instruction.
  std::vector<bool> IsResult(Nodes.size(), false);
  for (const Edge &E : G.edges())
    if (E.Flow == EdgeFlow::Data &&
        Nodes[E.Source].Kind == NodeKind::Instruction &&
        Nodes[E.Target].Kind == NodeKind::Variable) {
      Row[E.Target] = Row[E.Source];
      IsResult[E.Target] = true;
    }

  // Everything else beside an instruction takes the earliest row among its
  // placed neighbours: constants and live-ins their first user, callees
  // their first call, aggregates the first GEP or value they shape. Repeated
  // because aggregate chains are placed through their outer node.
  for (bool Changed = true; Changed;) {
    Changed = false;
    std::vector<int64_t> Best(Nodes.size(), -1);
    for (const Edge &E : G.edges())
      for (auto [A, B] : {std::pair(E.Source, E.Target),
                          std::pair(E.Target, E.Source)})
        if (Row[A] < 0 && Nodes[A].Kind != NodeKind::Instruction &&
            Row[B] >= 0 && (Best[A] < 0 || Row[B] < Best[A]))
          Best[A] = Row[B];
    for (size_t I = 0; I < Nodes.size(); ++I)
      if (Best[I] >= 0) {
        Row[I] = Best[I];
        Changed = true;
      }
  }

  std::vector<std::vector<uint32_t>> RowNodes(RowInst.size());
  std::vector<uint32_t> Unplaced;
  for (const Node &N : Nodes) {
    if (Row[N.Id] < 0)
      Unplaced.push_back(N.Id);
    else if (N.Kind != NodeKind::Instruction)
      RowNodes[Row[N.Id]].push_back(N.Id);
  }

  std::vector<Size> Sizes;
  double InstHalf = 0;
  for (const Node &N : Nodes) {
    Sizes.push_back(estimateSize(N));
    if (N.Kind == NodeKind::Instruction)
      InstHalf = std::max(InstHalf, Sizes.back().W / 2);
  }

  // Positions in inches, y growing upwards, so rows go down from 0.
  constexpr double ColGap = 0.35, RowGap = 0.3, BlockGap = 0.6,
                   LabelPad = 0.45, BoxPad = 0.25;
  std::vector<std::optional<std::pair<double, double>>> Pos(Nodes.size());
  struct Box {
    double MinX, MaxX, Top, Bottom;
  };
  std::map<int32_t, Box> Boxes;
  double Y = 0;
  for (const auto &[Block, Insts] : BlockInsts) {
    Box B{-InstHalf, InstHalf, Y, Y};
    Y -= LabelPad;
    for (uint32_t Inst : Insts) {
      int64_t R = Row[Inst];
      std::vector<uint32_t> Left, Right;
      for (uint32_t Id : RowNodes[R])
        (columnOf(Nodes[Id].Kind) == Column::Left ? Left : Right)
            .push_back(Id);
      // The result variable sits right next to its instruction.
      std::stable_partition(Left.begin(), Left.end(),
                            [&](uint32_t Id) { return IsResult[Id]; });

      double H = Sizes[Inst].H;
      for (uint32_t Id : RowNodes[R])
        H = std::max(H, Sizes[Id].H);
      double CY = Y - H / 2;
      Pos[Inst] = {0, CY};
      double X = -InstHalf - ColGap;
      for (uint32_t Id : Left) {
        Pos[Id] = {X - Sizes[Id].W / 2, CY};
        X -= Sizes[Id].W + ColGap;
      }
      B.MinX = std::min(B.MinX, X + ColGap);
      X = InstHalf + ColGap;
      for (uint32_t Id : Right) {
        Pos[Id] = {X + Sizes[Id].W / 2, CY};
        X += Sizes[Id].W + ColGap;
      }
      B.MaxX = std::max(B.MaxX, X - ColGap);
      Y -= H + RowGap;
    }
    B.Bottom = Y + RowGap;
    Boxes[Block] = B;
    Y -= BlockGap;
  }
  for (uint32_t Id : Unplaced) {
    double X = Nodes[Id].Kind == NodeKind::Instruction
                   ? 0
                   : InstHalf + ColGap + Sizes[Id].W / 2;
    Pos[Id] = {X, Y - Sizes[Id].H / 2};
    Y -= Sizes[Id].H + RowGap;
  }

  // Function and source loop, then one line per IR loop.
  std::string Title = G.name();
  if (const auto &Src = G.source())
    Title += " " + sys::path::filename(Src->File).str() + ":" +
             std::to_string(Src->Line) + ":" + std::to_string(Src->Column);
  for (auto [Idx, Loop] : enumerate(G.loops())) {
    Title += "\nloop " + std::to_string(Idx) + ": " + Loop.Header +
             " (depth " + std::to_string(Loop.Depth) + ")";
    if (Loop.Hints)
      Title += hintsLabel(*Loop.Hints);
    if (const auto &T = Loop.Trip) {
      Title += T->Exact ? " trip " + std::to_string(*T->Exact) : " trip ?";
      if (T->Multiple > 1)
        Title += ", multiple of " + std::to_string(T->Multiple);
      if (T->Max && !T->Exact)
        Title += ", max " + std::to_string(*T->Max);
    }
  }
  OS << "digraph \"" << DOT::EscapeString(Title) << "\" {\n"
     << "  label=\"" << DOT::EscapeString(Title) << "\"; labelloc=t;\n"
     << "  layout=neato; splines=true; overlap=true; "
        "outputorder=edgesfirst;\n"
     << "  node [fontname=\"monospace\"];\n"
     << "  edge [fontname=\"monospace\", fontsize=10];\n";

  // A block's box is its cluster; two invisible corner points stretch it
  // over the whole rows plus room for the label.
  for (const auto &[Block, Insts] : BlockInsts) {
    const Box &B = Boxes[Block];
    OS << "  subgraph cluster_b" << Block << " {\n"
       << "    label=\"" << Block << ": "
       << DOT::EscapeString(blockLabel(G.blocks()[Block]))
       << "\"; labeljust=l; fontsize=11; fontname=\"monospace\";\n"
       << "    style=\"dashed,rounded\"; color=\"#999999\";\n"
       << "    b" << Block << "_tl [shape=point, style=invis, pos=\""
       << format("%.3f,%.3f", B.MinX - BoxPad, B.Top) << "!\"];\n"
       << "    b" << Block << "_br [shape=point, style=invis, pos=\""
       << format("%.3f,%.3f", B.MaxX + BoxPad, B.Bottom - BoxPad)
       << "!\"];\n";
    for (const Node &N : Nodes)
      if (Row[N.Id] >= 0 && Nodes[RowInst[Row[N.Id]]].Block == Block)
        writeNode(N, OS, "    ", Pos[N.Id]);
    OS << "  }\n";
  }
  for (uint32_t Id : Unplaced)
    writeNode(Nodes[Id], OS, "  ", Pos[Id]);

  for (const Edge &E : G.edges()) {
    OS << "  n" << E.Source << " -> n" << E.Target << " [color=\""
       << edgeColor(E.Flow) << "\"";
    if (E.Position != 0)
      OS << ", headlabel=\"" << E.Position << "\"";
    if (E.Flow == EdgeFlow::Memory)
      OS << ", style=dashed";
    else if (E.Flow == EdgeFlow::Type)
      OS << ", style=dotted";
    OS << "];\n";
  }
  OS << "}\n";
}
