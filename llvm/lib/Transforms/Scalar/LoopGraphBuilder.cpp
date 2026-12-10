//===- LoopGraphBuilder.cpp - ProGraML-style graph of one source loop -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// See LoopGraphBuilder.h. The construction is a port of ProGraML's
// LlvmGraphBuilder (programl/ir/llvm/internal/program_graph_builder.cc, Apache
// 2.0) by way of newprograml's protobuf-free C++ rewrite, restricted to a loop
// region instead of a whole module.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopGraphBuilder.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/ModuleSlotTracker.h"
#include "llvm/Support/raw_ostream.h"

#include <memory>
#include <optional>

using namespace llvm;
using namespace llvm::hedatu;

std::string llvm::hedatu::typeToken(const Type *T) {
  if (const auto *IT = dyn_cast<IntegerType>(T))
    return ("i" + Twine(IT->getBitWidth())).str();
  if (T->isPointerTy())
    return "ptr";
  if (const auto *VT = dyn_cast<FixedVectorType>(T))
    return ("<" + Twine(VT->getNumElements()) + " x " +
            typeToken(VT->getElementType()) + ">")
        .str();
  if (const auto *VT = dyn_cast<ScalableVectorType>(T))
    return ("<vscale x " + Twine(VT->getMinNumElements()) + " x " +
            typeToken(VT->getElementType()) + ">")
        .str();
  if (const auto *AT = dyn_cast<ArrayType>(T))
    return "[* x " + typeToken(AT->getElementType()) + "]";
  if (T->isStructTy())
    return "struct";
  if (T->isFunctionTy())
    return "fn";
  // void, the floating-point types, label, metadata, token, ...
  std::string S;
  raw_string_ostream OS(S);
  T->print(OS);
  return S;
}

std::string llvm::hedatu::instructionToken(const Instruction &I) {
  StringRef Opcode = I.getOpcodeName();
  if (const auto *Cmp = dyn_cast<CmpInst>(&I))
    return (Opcode + " " + CmpInst::getPredicateName(Cmp->getPredicate()))
        .str();
  if (const auto *Call = dyn_cast<CallBase>(&I)) {
    if (Intrinsic::ID ID = Call->getIntrinsicID())
      return (Opcode + " " + Intrinsic::getBaseName(ID)).str();
    return Opcode.str();
  }
  if (const auto *Load = dyn_cast<LoadInst>(&I))
    return (Opcode + " " + typeToken(Load->getType())).str();
  if (const auto *Store = dyn_cast<StoreInst>(&I))
    return (Opcode + " " + typeToken(Store->getValueOperand()->getType()))
        .str();
  if (const auto *GEP = dyn_cast<GetElementPtrInst>(&I))
    return (Opcode + " " + typeToken(GEP->getSourceElementType())).str();
  return Opcode.str();
}

namespace {

class GraphBuilder {
public:
  GraphBuilder(const Function &F, const LoopInfo &LI, const DominatorTree &DT,
               bool WithFullText)
      : F(F), LI(LI), DT(DT) {
    if (WithFullText) {
      // One slot tracker for the whole graph: printing a value without one
      // renumbers its function every time, quadratic in the region size.
      MST = std::make_unique<ModuleSlotTracker>(
          F.getParent(), /*ShouldInitializeAllMetadata=*/false);
      MST->incorporateFunction(F);
    }
  }

  LoopGraph build(ArrayRef<GraphFragment> Fragments);

private:
  void collectRegion(ArrayRef<GraphFragment> Fragments);
  void collectGlue(ArrayRef<GraphFragment> Fragments);
  bool keepsInstruction(const Instruction &I) const;
  void addInstructions();
  void addControlFlow();
  void addOperands();
  void addLiveOuts();

  bool inRegion(const BasicBlock *BB) const { return BlockRole.count(BB); }

  uint32_t addNode(GraphNodeKind Kind, std::string Text, GraphRole Role,
                   const Value *Printed, bool AsOperand);
  void addEdge(GraphEdgeFlow Flow, uint32_t Source, uint32_t Target,
               uint32_t Position) {
    G.Edges.push_back({Flow, Source, Target, Position});
  }
  uint32_t exitNode();
  uint32_t liveInNode(const Value &V);
  uint32_t constantNode(const Constant &C);

  const Function &F;
  const LoopInfo &LI;
  const DominatorTree &DT;
  std::unique_ptr<ModuleSlotTracker> MST;

  LoopGraph G;
  /// Region membership and each block's role.
  DenseMap<const BasicBlock *, GraphRole> BlockRole;
  /// The region's blocks in function layout order, so the graph never
  /// depends on the order a DenseMap happens to iterate in.
  SmallVector<const BasicBlock *, 16> Blocks;
  /// When the region's entry is a glue block, the part of it the region
  /// keeps; see collectGlue.
  const BasicBlock *GlueEntry = nullptr;
  SmallPtrSet<const Instruction *, 8> GlueEntryKept;
  DenseMap<const Instruction *, uint32_t> InstNode;
  DenseMap<const BasicBlock *, uint32_t> FirstNode;
  DenseMap<const BasicBlock *, uint32_t> LastNode;
  DenseMap<const Value *, uint32_t> LiveInNodes;
  DenseMap<const Constant *, uint32_t> ConstantNodes;
  std::optional<uint32_t> Exit;
};

} // namespace

uint32_t GraphBuilder::addNode(GraphNodeKind Kind, std::string Text,
                               GraphRole Role, const Value *Printed,
                               bool AsOperand) {
  uint32_t Index = G.Kind.size();
  G.Kind.push_back(Kind);
  G.Text.push_back(std::move(Text));
  G.Role.push_back(Role);
  if (MST) {
    std::string S;
    if (Printed) {
      raw_string_ostream OS(S);
      if (AsOperand)
        Printed->printAsOperand(OS, /*PrintType=*/true, *MST);
      else
        Printed->print(OS, *MST);
      // The instruction printer indents by two spaces.
      S.erase(0, S.find_first_not_of(' '));
    }
    G.FullText.push_back(std::move(S));
  }
  return Index;
}

uint32_t GraphBuilder::exitNode() {
  if (!Exit)
    Exit = addNode(GraphNodeKind::Exit, "[exit]", GraphRole::External,
                   /*Printed=*/nullptr, /*AsOperand=*/false);
  return *Exit;
}

// Arguments and instructions outside the region are deduplicated, as
// ProGraML does for arguments: one node per value, fanning out to every use.
uint32_t GraphBuilder::liveInNode(const Value &V) {
  auto [It, Inserted] = LiveInNodes.try_emplace(&V, 0);
  if (Inserted)
    It->second = addNode(GraphNodeKind::Variable, typeToken(V.getType()),
                         GraphRole::External, &V, /*AsOperand=*/true);
  return It->second;
}

uint32_t GraphBuilder::constantNode(const Constant &C) {
  auto [It, Inserted] = ConstantNodes.try_emplace(&C, 0);
  if (Inserted)
    It->second = addNode(GraphNodeKind::Constant, typeToken(C.getType()),
                         GraphRole::External, &C, /*AsOperand=*/true);
  return It->second;
}

void GraphBuilder::collectRegion(ArrayRef<GraphFragment> Fragments) {
  for (const GraphFragment &Frag : Fragments)
    for (const BasicBlock *BB : Frag.L->blocks())
      BlockRole[BB] = Frag.Role;
  if (Fragments.size() > 1)
    collectGlue(Fragments);
  for (const BasicBlock &BB : F)
    if (inRegion(&BB))
      Blocks.push_back(&BB);
}

// Walks backwards from every fragment header and keeps each block outside
// the fragments that is reachable that way without going past Entry -- the
// nearest common dominator of the headers -- and that sits at the fragments'
// own loop level. Entry is where LoopVectorize's checks start; stopping
// there keeps an enclosing loop's body (reachable backwards through its
// latch when Entry is that loop's header) out of the region.
//
// LoopVectorize does not split the checks off: they end the original
// preheader, which at -O3 also holds whatever code ran before the loop. So
// of a glue Entry only the terminator and what feeds it within the block is
// kept -- the trip-count arithmetic and the minimum-iterations compare -- and
// any other value of that block the region uses becomes a live-in.
void GraphBuilder::collectGlue(ArrayRef<GraphFragment> Fragments) {
  const Loop *Parent = Fragments.front().L->getParentLoop();
  if (any_of(Fragments, [&](const GraphFragment &Frag) {
        return Frag.L->getParentLoop() != Parent;
      }))
    return; // Not siblings: no vectorizer glue to look for.

  BasicBlock *Entry = Fragments.front().L->getHeader();
  for (const GraphFragment &Frag : Fragments.drop_front())
    Entry = DT.findNearestCommonDominator(Entry, Frag.L->getHeader());
  if (!Entry)
    return;

  SmallPtrSet<const BasicBlock *, 32> Visited;
  SmallVector<const BasicBlock *, 32> Worklist;
  for (const GraphFragment &Frag : Fragments)
    if (Visited.insert(Frag.L->getHeader()).second)
      Worklist.push_back(Frag.L->getHeader());

  while (!Worklist.empty()) {
    const BasicBlock *BB = Worklist.pop_back_val();
    if (BB == Entry)
      continue;
    for (const BasicBlock *Pred : predecessors(BB)) {
      if (!Visited.insert(Pred).second)
        continue;
      if (!inRegion(Pred)) {
        if (!DT.isReachableFromEntry(Pred) || LI.getLoopFor(Pred) != Parent ||
            !DT.dominates(Entry, Pred))
          continue;
        BlockRole[Pred] = GraphRole::Glue;
        ++G.NumGlueBlocks;
      }
      Worklist.push_back(Pred);
    }
  }

  if (BlockRole.lookup(Entry) != GraphRole::Glue)
    return;
  GlueEntry = Entry;
  SmallVector<const Instruction *, 8> Slice{Entry->getTerminator()};
  GlueEntryKept.insert(Entry->getTerminator());
  while (!Slice.empty()) {
    const Instruction *I = Slice.pop_back_val();
    for (const Value *Op : I->operands())
      if (const auto *OpI = dyn_cast<Instruction>(Op))
        if (OpI->getParent() == Entry && GlueEntryKept.insert(OpI).second)
          Slice.push_back(OpI);
  }
}

bool GraphBuilder::keepsInstruction(const Instruction &I) const {
  return I.getParent() != GlueEntry || GlueEntryKept.contains(&I);
}

// One node per instruction, chained by position-0 control edges in block
// order.
void GraphBuilder::addInstructions() {
  for (const BasicBlock *BB : Blocks) {
    GraphRole Role = BlockRole.lookup(BB);
    std::optional<uint32_t> Previous;
    for (const Instruction &I : BB->instructionsWithoutDebug()) {
      if (!keepsInstruction(I))
        continue;
      uint32_t Node = addNode(GraphNodeKind::Instruction, instructionToken(I),
                              Role, &I, /*AsOperand=*/false);
      InstNode[&I] = Node;
      if (Previous)
        addEdge(GraphEdgeFlow::Control, *Previous, Node, 0);
      else
        FirstNode[BB] = Node;
      Previous = Node;
    }
    // Every block ends in a terminator, which is never a debug instruction
    // and is always kept.
    LastNode[BB] = *Previous;
  }
}

// Terminator -> each successor's first instruction, positioned by successor
// index; a successor outside the region is EXIT. An edge into a block that
// dominates its source closes a loop and is a Back edge.
void GraphBuilder::addControlFlow() {
  for (const BasicBlock *BB : Blocks) {
    uint32_t Position = 0;
    for (const BasicBlock *Succ : successors(BB)) {
      auto It = FirstNode.find(Succ);
      if (It == FirstNode.end())
        addEdge(GraphEdgeFlow::Control, LastNode[BB], exitNode(), Position);
      else
        addEdge(DT.dominates(Succ, BB) ? GraphEdgeFlow::Back
                                       : GraphEdgeFlow::Control,
                LastNode[BB], It->second, Position);
      ++Position;
    }
  }
}

// Data edges, positioned by operand index. As in ProGraML, a region
// instruction's result gets a fresh VARIABLE node per use (producer ->
// variable -> consumer), the variable taking its consumer's role; callees,
// block labels, inline asm and metadata are not data.
void GraphBuilder::addOperands() {
  for (const BasicBlock *BB : Blocks) {
    GraphRole Role = BlockRole.lookup(BB);
    for (const Instruction &I : BB->instructionsWithoutDebug()) {
      if (!keepsInstruction(I))
        continue;
      uint32_t Consumer = InstNode.lookup(&I);
      for (const Use &U : I.operands()) {
        const Value *V = U.get();
        uint32_t Position = U.getOperandNo();
        if (isa<Function, BasicBlock, InlineAsm, MetadataAsValue>(V))
          continue;
        if (const auto *Producer = dyn_cast<Instruction>(V)) {
          auto It = InstNode.find(Producer);
          if (It == InstNode.end()) {
            addEdge(GraphEdgeFlow::Data, liveInNode(*V), Consumer, Position);
            continue;
          }
          uint32_t Variable =
              addNode(GraphNodeKind::Variable, typeToken(V->getType()), Role,
                      V, /*AsOperand=*/true);
          addEdge(GraphEdgeFlow::Data, It->second, Variable, 0);
          addEdge(GraphEdgeFlow::Data, Variable, Consumer, Position);
        } else if (isa<Argument>(V)) {
          addEdge(GraphEdgeFlow::Data, liveInNode(*V), Consumer, Position);
        } else if (const auto *C = dyn_cast<Constant>(V)) {
          addEdge(GraphEdgeFlow::Data, constantNode(*C), Consumer, Position);
        }
      }
    }
  }
}

// A region value used after the region -- a reduction's result, the final
// induction value -- feeds EXIT through one live-out VARIABLE node.
void GraphBuilder::addLiveOuts() {
  for (const BasicBlock *BB : Blocks) {
    GraphRole Role = BlockRole.lookup(BB);
    for (const Instruction &I : BB->instructionsWithoutDebug()) {
      if (!keepsInstruction(I))
        continue;
      bool UsedOutside = any_of(I.users(), [&](const User *U) {
        const auto *UserInst = dyn_cast<Instruction>(U);
        return UserInst && !isa<DbgInfoIntrinsic>(UserInst) &&
               !InstNode.count(UserInst);
      });
      if (!UsedOutside)
        continue;
      uint32_t Variable = addNode(GraphNodeKind::Variable,
                                  typeToken(I.getType()), Role, &I,
                                  /*AsOperand=*/true);
      addEdge(GraphEdgeFlow::Data, InstNode.lookup(&I), Variable, 0);
      addEdge(GraphEdgeFlow::Data, Variable, exitNode(), 0);
    }
  }
}

LoopGraph GraphBuilder::build(ArrayRef<GraphFragment> Fragments) {
  collectRegion(Fragments);
  G.NumRegionBlocks = Blocks.size();
  addInstructions();
  addControlFlow();
  addOperands();
  addLiveOuts();
  return std::move(G);
}

LoopGraph llvm::hedatu::buildLoopGraph(ArrayRef<GraphFragment> Fragments,
                                       const LoopInfo &LI,
                                       const DominatorTree &DT,
                                       bool WithFullText) {
  assert(!Fragments.empty() && "a loop graph needs at least one fragment");
  const Function &F = *Fragments.front().L->getHeader()->getParent();
  return GraphBuilder(F, LI, DT, WithFullText).build(Fragments);
}
