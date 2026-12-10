#include "llvm/Transforms/Scalar/Perfograph/GraphBuilder.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/ModuleSlotTracker.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <type_traits>
#include <optional>

using namespace llvm;
using namespace perfograph;

namespace {

std::string typeToString(const Type *Ty) {
  std::string S;
  raw_string_ostream OS(S);
  Ty->print(OS);
  return OS.str();
}

// Canonical decimal of an integer: signed, as LLVM prints integers, except
// i1 as 0/1 rather than 0/-1.
std::string signedDecimal(const APInt &V) {
  SmallString<32> S;
  V.toString(S, /*Radix=*/10, /*Signed=*/V.getBitWidth() != 1);
  return S.str().str();
}

// Shortest "%g" decimal that reads back as exactly V: 0.2, 3, 1e+20.
// Stands in for floating-point std::to_chars, which libstdc++ only has from
// GCC 11 on; same digits, though "%g" keeps small magnitudes in fixed
// notation (0.0001 where to_chars prints 1e-04). inf and nan print as such.
template <typename T> std::string shortestRoundTrip(T V) {
  char Buf[64];
  for (int Precision = 1; Precision <= std::numeric_limits<T>::max_digits10;
       ++Precision) {
    snprintf(Buf, sizeof(Buf), "%.*g", Precision, static_cast<double>(V));
    T Back;
    if constexpr (std::is_same_v<T, float>)
      Back = strtof(Buf, nullptr);
    else
      Back = strtod(Buf, nullptr);
    if (Back == V || V != V)
      break;
  }
  return Buf;
}

// Layer 3: canonical decimal value of an integer or floating-point constant,
// or of the scalar a vector constant splats; std::nullopt for anything else.
std::optional<std::string> numericValue(const Constant *C) {
  if (C->getType()->isVectorTy())
    if (const Constant *Splat = C->getSplatValue())
      C = Splat;

  if (const auto *CI = dyn_cast<ConstantInt>(C))
    return signedDecimal(CI->getValue());

  if (const auto *CF = dyn_cast<ConstantFP>(C)) {
    // Shortest decimal that round-trips: 0.2, 3, 1e+20. APFloat::toString
    // prints the full precision instead (0.20000000000000001), so it is only
    // the fallback for formats without a native C++ type.
    const APFloat &AF = CF->getValueAPF();
    if (&AF.getSemantics() == &APFloat::IEEEsingle())
      return shortestRoundTrip(AF.convertToFloat());
    if (&AF.getSemantics() == &APFloat::IEEEdouble())
      return shortestRoundTrip(AF.convertToDouble());
    SmallString<32> S;
    AF.toString(S);
    return S.str().str();
  }

  return std::nullopt;
}

// Layer 4: types represented as a chain of Aggregate nodes.
bool isAggregateShape(const Type *Ty) {
  return isa<ArrayType>(Ty) || isa<VectorType>(Ty);
}

// Layer 4: a type with the lengths of its arrays and vectors dropped, so the
// vocabulary does not grow with every size: [512 x [256 x double]] ->
// "[x [x double]]", <vscale x 4 x float> -> "<vscale x float>". Struct
// elements are "struct".
std::string shapeText(const Type *Ty) {
  if (const auto *AT = dyn_cast<ArrayType>(Ty))
    return "[x " + shapeText(AT->getElementType()) + "]";
  if (const auto *VT = dyn_cast<VectorType>(Ty))
    return (isa<ScalableVectorType>(VT) ? "<vscale x " : "<x ") +
           shapeText(VT->getElementType()) + ">";
  if (Ty->isStructTy())
    return "struct";
  return typeToString(Ty);
}

// Layer 5: role of BB among the graph's IR loops.
LoopRole loopRole(ArrayRef<const Loop *> Loops, const BasicBlock *BB) {
  LoopRole R;
  for (auto [Idx, L] : enumerate(Loops)) {
    if (!L->contains(BB))
      continue;
    R.Loop = Idx;
    R.Header = BB == L->getHeader();
    R.Latch = L->isLoopLatch(BB);
    R.Exiting = L->isLoopExiting(BB);
    for (const Loop *Sub : L->getLoopsInPreorder())
      if (Sub != L && Sub->contains(BB))
        ++R.Nesting;
    break;
  }
  return R;
}

// Layer 5: the loop metadata LoopUnrollPass reads.
LoopHints loopHints(const Loop &L) {
  LoopHints H;
  H.Vectorized = getBooleanLoopAttribute(&L, "llvm.loop.isvectorized");
  H.UnrollDisable = getBooleanLoopAttribute(&L, "llvm.loop.unroll.disable");
  H.UnrollEnable = getBooleanLoopAttribute(&L, "llvm.loop.unroll.enable");
  H.UnrollFull = getBooleanLoopAttribute(&L, "llvm.loop.unroll.full");
  H.UnrollRuntimeDisable =
      getBooleanLoopAttribute(&L, "llvm.loop.unroll.runtime.disable");
  if (std::optional<int> Count =
          getOptionalIntLoopAttribute(&L, "llvm.loop.unroll.count"))
    H.UnrollCount = *Count;
  return H;
}

std::string printSCEV(const SCEV *S) {
  std::string Str;
  raw_string_ostream OS(Str);
  S->print(OS);
  return OS.str();
}

// Layer 6: node text of a SCEV expression: its operator. Recurrences of the
// graph's loops are "addrec"; those of enclosing loops, which can appear in
// their starts and bounds, "addrec.outer".
const char *scevOperator(const SCEV *S, ArrayRef<const Loop *> Loops) {
  switch (S->getSCEVType()) {
  case scConstant:
    return "constant";
  case scVScale:
    return "vscale";
  case scTruncate:
    return "trunc";
  case scZeroExtend:
    return "zext";
  case scSignExtend:
    return "sext";
  case scAddExpr:
    return "add";
  case scMulExpr:
    return "mul";
  case scUDivExpr:
    return "udiv";
  case scAddRecExpr:
    return is_contained(Loops, cast<SCEVAddRecExpr>(S)->getLoop())
               ? "addrec"
               : "addrec.outer";
  case scUMaxExpr:
    return "umax";
  case scSMaxExpr:
    return "smax";
  case scUMinExpr:
    return "umin";
  case scSMinExpr:
    return "smin";
  case scSequentialUMinExpr:
    return "umin_seq";
  case scPtrToInt:
    return "ptrtoint";
  case scUnknown:
    return "unknown";
  case scCouldNotCompute:
    return "[unknown]";
  }
  return "[unknown]";
}

// Layer 6: the loop's trip count as ScalarEvolution, and LoopUnrollPass,
// see it.
TripInfo tripInfo(const Loop &L, ScalarEvolution &SE) {
  TripInfo T;
  if (unsigned Count = SE.getSmallConstantTripCount(&L))
    T.Exact = Count;
  if (unsigned Max = SE.getSmallConstantMaxTripCount(&L))
    T.Max = Max;
  T.Multiple = SE.getSmallConstantTripMultiple(&L);
  T.BackedgeTaken = printSCEV(SE.getBackedgeTakenCount(&L));
  return T;
}

// Builds the graph of a set of blocks of one function: all of them for a
// function graph, the loop's blocks for a loop graph. Holds the Value -> node
// maps that later layers will need to attach extra nodes and edges to
// existing ones.
class RegionGraphBuilder {
public:
  // IRLoops are the loops the blocks belong to, for loop graphs; SE enables
  // layer 6.
  RegionGraphBuilder(const Function &F, ArrayRef<const BasicBlock *> Blocks,
                     const BuilderOptions &Opts,
                     ArrayRef<const Loop *> IRLoops = {},
                     ScalarEvolution *SE = nullptr)
      : Blocks(Blocks), RegionBlocks(Blocks.begin(), Blocks.end()),
        Loops(IRLoops.begin(), IRLoops.end()), SE(SE), Opts(Opts),
        MST(F.getParent()), G(F.getName().str()) {
    MST.incorporateFunction(F);
  }

  Graph build();

  // Printed operand, regardless of BuilderOptions::EmitFullText.
  std::string printValue(const Value *V, bool PrintType = true);

private:
  void addInstructionNodes();
  void addOperandEdges(const Instruction &I);
  void addControlEdges();
  void addCallEdge(const CallBase &CB);
  void addScalarEvolution();
  uint32_t getOrCreateScevNode(const SCEV *S, unsigned Depth);
  uint32_t scevOperandNode(const SCEV *S, unsigned Depth);
  uint32_t addCountConstant(unsigned Count);

  uint32_t getOrCreateValueNode(const Value *V);
  uint32_t addConstantNode(const Constant *C, int32_t Block);
  uint32_t getOrCreateCalleeNode(const CallBase &CB);
  uint32_t getOrCreateExitNode(const BasicBlock *Exit);
  uint32_t getOrCreateAggregateNode(const Type *Ty);
  void attachAggregate(const Type *Ty, uint32_t Node);
  std::string valueTypeText(const Type *Ty) const;
  void annotateValueType(const Type *Ty, uint32_t Node);
  std::string instructionText(const Instruction &I) const;

  std::string printInstruction(const Instruction &I);
  std::string printOperand(const Value *V, bool PrintType = true);

  ArrayRef<const BasicBlock *> Blocks;
  SmallPtrSet<const BasicBlock *, 16> RegionBlocks;
  SmallVector<const Loop *, 2> Loops;
  ScalarEvolution *SE;
  const BuilderOptions &Opts;
  ModuleSlotTracker MST;
  Graph G;

  DenseMap<const BasicBlock *, int32_t> BlockIndex;
  DenseMap<const Instruction *, uint32_t> InstNode;
  // Variable nodes: instruction results, arguments, globals and live-ins.
  DenseMap<const Value *, uint32_t> ValueNode;
  // Callee nodes, keyed by the called value (Function or InlineAsm), or by
  // nullptr for all indirect calls.
  DenseMap<const Value *, uint32_t> CalleeNode;
  // "[exit]" nodes, keyed by the exit block outside the region.
  DenseMap<const BasicBlock *, uint32_t> ExitNode;
  // Aggregate nodes, keyed by the (uniqued) array or vector type.
  DenseMap<const Type *, uint32_t> AggregateNode;
  // Layer 6: SCEV expression nodes, keyed by the (uniqued) expression.
  DenseMap<const SCEV *, uint32_t> ScevNode;
};

} // namespace

std::string RegionGraphBuilder::printInstruction(const Instruction &I) {
  if (!Opts.EmitFullText)
    return {};
  std::string S;
  raw_string_ostream OS(S);
  I.print(OS, MST);
  return StringRef(OS.str()).ltrim().str();
}

std::string RegionGraphBuilder::printOperand(const Value *V, bool PrintType) {
  if (!Opts.EmitFullText)
    return {};
  return printValue(V, PrintType);
}

std::string RegionGraphBuilder::printValue(const Value *V, bool PrintType) {
  std::string S;
  raw_string_ostream OS(S);
  V->printAsOperand(OS, PrintType, MST);
  return OS.str();
}

// Results of instructions inside the region get their Variable node eagerly
// in addInstructionNodes(). Everything else (arguments, globals, results of
// instructions outside the region) is created on first use, so unused values
// do not appear as isolated nodes.
uint32_t RegionGraphBuilder::getOrCreateValueNode(const Value *V) {
  auto It = ValueNode.find(V);
  if (It != ValueNode.end())
    return It->second;
  assert((!isa<Instruction>(V) ||
          !RegionBlocks.contains(cast<Instruction>(V)->getParent())) &&
         "results of region instructions must be created eagerly");
  uint32_t Id = G.addNode(NodeKind::Variable, valueTypeText(V->getType()),
                          printOperand(V), /*Block=*/-1);
  ValueNode[V] = Id;
  annotateValueType(V->getType(), Id);
  if (const auto *GV = dyn_cast<GlobalVariable>(V))
    attachAggregate(GV->getValueType(), Id);
  return Id;
}

uint32_t RegionGraphBuilder::addConstantNode(const Constant *C,
                                             int32_t Block) {
  uint32_t Id =
      G.addNode(NodeKind::Constant, valueTypeText(C->getType()),
                printOperand(C), Block,
                Opts.ConstantValues ? numericValue(C) : std::nullopt);
  annotateValueType(C->getType(), Id);
  return Id;
}

// One node per dimension, inner dimensions first so a chain reads inner ->
// outer, as in PERFOGRAPH Fig. 4b. Text is the shape without lengths and the
// value is this dimension's length: [512 x [256 x double]] has text
// "[x [x double]]" and value "512", its inner node "[x double]" and "256".
uint32_t RegionGraphBuilder::getOrCreateAggregateNode(const Type *Ty) {
  auto It = AggregateNode.find(Ty);
  if (It != AggregateNode.end())
    return It->second;

  const Type *Elem;
  uint64_t Length;
  if (const auto *AT = dyn_cast<ArrayType>(Ty)) {
    Elem = AT->getElementType();
    Length = AT->getNumElements();
  } else {
    const auto *VT = cast<VectorType>(Ty);
    Elem = VT->getElementType();
    Length = VT->getElementCount().getKnownMinValue();
  }

  std::optional<uint32_t> Inner;
  if (isAggregateShape(Elem))
    Inner = getOrCreateAggregateNode(Elem);

  uint32_t Id = G.addNode(NodeKind::Aggregate, shapeText(Ty),
                          Opts.EmitFullText ? typeToString(Ty) : "",
                          /*Block=*/-1, std::to_string(Length));
  if (Inner)
    G.addEdge(*Inner, Id, EdgeFlow::Type);
  AggregateNode[Ty] = Id;
  return Id;
}

void RegionGraphBuilder::attachAggregate(const Type *Ty, uint32_t Node) {
  if (Opts.AggregateTypes && isAggregateShape(Ty))
    G.addEdge(getOrCreateAggregateNode(Ty), Node, EdgeFlow::Type);
}

// Text of a variable or constant node: its type, but with layer 4 a vector
// type loses its width, which becomes the VectorWidth feature instead.
std::string RegionGraphBuilder::valueTypeText(const Type *Ty) const {
  if (Opts.AggregateTypes && isa<VectorType>(Ty))
    return shapeText(Ty);
  return typeToString(Ty);
}

// Layer 4 for a value's own type. A vector value carries its width as a
// feature rather than linking to a shared vector-type node, which would
// become a hub connected to every vector value of the loop. An array value
// (rare in SSA form) links to its chain.
void RegionGraphBuilder::annotateValueType(const Type *Ty, uint32_t Node) {
  if (!Opts.AggregateTypes)
    return;
  if (const auto *VT = dyn_cast<VectorType>(Ty))
    G.setVectorWidth(Node, VT->getElementCount().getKnownMinValue());
  else
    attachAggregate(Ty, Node);
}

// Text of an instruction node: its opcode, as in ProGraML; with layer 7 an
// icmp also keeps its predicate ("icmp slt"), which decides how a loop
// bound is tested.
std::string RegionGraphBuilder::instructionText(const Instruction &I) const {
  std::string Text = I.getOpcodeName();
  if (const auto *Cmp = dyn_cast<ICmpInst>(&I); Cmp && Opts.Predicates)
    Text += " " + CmpInst::getPredicateName(Cmp->getPredicate()).str();
  return Text;
}

// Callee text is chosen to keep the vocabulary meaningful:
//   intrinsics        -> base name without type suffix ("llvm.fmuladd")
//   declarations      -> symbol name ("sqrt"); library calls carry meaning
//   defined functions -> "[internal]"; their names are arbitrary
//   inline asm        -> "[inline-asm]", indirect calls -> "[indirect]"
uint32_t RegionGraphBuilder::getOrCreateCalleeNode(const CallBase &CB) {
  const Value *Called = CB.getCalledOperand()->stripPointerCasts();
  const Function *Callee = dyn_cast<Function>(Called);
  const Value *Key = Callee || isa<InlineAsm>(Called) ? Called : nullptr;

  auto It = CalleeNode.find(Key);
  if (It != CalleeNode.end())
    return It->second;

  std::string Text, FullText;
  if (Callee && Callee->isIntrinsic()) {
    Text = Intrinsic::getBaseName(Callee->getIntrinsicID()).str();
    FullText = Callee->getName().str();
  } else if (Callee && Callee->isDeclaration()) {
    Text = FullText = Callee->getName().str();
  } else if (Callee) {
    Text = "[internal]";
    FullText = Callee->getName().str();
  } else if (isa<InlineAsm>(Called)) {
    Text = FullText = "[inline-asm]";
  } else {
    Text = FullText = "[indirect]";
  }
  if (!Opts.EmitFullText)
    FullText.clear();

  uint32_t Id = G.addNode(NodeKind::Callee, std::move(Text),
                          std::move(FullText), /*Block=*/-1);
  CalleeNode[Key] = Id;
  return Id;
}

uint32_t RegionGraphBuilder::getOrCreateExitNode(const BasicBlock *Exit) {
  auto It = ExitNode.find(Exit);
  if (It != ExitNode.end())
    return It->second;
  std::string FullText =
      Opts.EmitFullText ? "exit to " + printOperand(Exit, false) : "";
  uint32_t Id = G.addNode(NodeKind::Instruction, "[exit]", std::move(FullText),
                          /*Block=*/-1);
  ExitNode[Exit] = Id;
  return Id;
}

void RegionGraphBuilder::addInstructionNodes() {
  for (const BasicBlock *BB : Blocks) {
    // Block names are kept even without EmitFullText: they are short and
    // identify the block.
    BlockInfo Info{printValue(BB, /*PrintType=*/false), std::nullopt};
    if (!Loops.empty() && Opts.LoopFeatures)
      Info.Role = loopRole(Loops, BB);
    int32_t BlockIdx = G.addBlock(std::move(Info));
    BlockIndex[BB] = BlockIdx;
    for (const Instruction &I : BB->instructionsWithoutDebug()) {
      uint32_t Id = G.addNode(NodeKind::Instruction, instructionText(I),
                              printInstruction(I), BlockIdx);
      InstNode[&I] = Id;
      // Layer 4: the shape a GEP indexes into, or an alloca allocates.
      if (const auto *GEP = dyn_cast<GetElementPtrInst>(&I))
        attachAggregate(GEP->getSourceElementType(), Id);
      else if (const auto *AI = dyn_cast<AllocaInst>(&I))
        attachAggregate(AI->getAllocatedType(), Id);
      if (!I.getType()->isVoidTy()) {
        uint32_t Var = G.addNode(NodeKind::Variable,
                                 valueTypeText(I.getType()), printOperand(&I),
                                 BlockIdx);
        ValueNode[&I] = Var;
        G.addEdge(Id, Var, EdgeFlow::Data);
        annotateValueType(I.getType(), Var);
      }
    }
  }
}

void RegionGraphBuilder::addOperandEdges(const Instruction &I) {
  uint32_t Inst = InstNode.lookup(&I);
  int32_t Block = BlockIndex.lookup(I.getParent());
  const auto *CB = dyn_cast<CallBase>(&I);

  for (const Use &U : I.operands()) {
    const Value *V = U.get();
    uint32_t Pos = U.getOperandNo();

    // Successor blocks are represented by control edges.
    if (isa<BasicBlock>(V) || isa<MetadataAsValue>(V))
      continue;
    // Direct callees and inline asm are represented by the call edge;
    // an indirect callee pointer stays a regular data operand.
    if (CB && CB->isCallee(&U) &&
        (isa<Function>(V->stripPointerCasts()) || isa<InlineAsm>(V)))
      continue;

    uint32_t Src;
    if (isa<Instruction>(V) || isa<Argument>(V) || isa<GlobalValue>(V))
      Src = getOrCreateValueNode(V);
    else if (const auto *C = dyn_cast<Constant>(V))
      Src = addConstantNode(C, Block);
    else
      continue;
    G.addEdge(Src, Inst, EdgeFlow::Data, Pos);

    // Layer 2: the store writes through its pointer operand. Points at the
    // same node as the operand edge, including a per-use constant node when
    // the address is a constant expression.
    if (Opts.StoreAddressEdges && isa<StoreInst>(I) &&
        Pos == StoreInst::getPointerOperandIndex())
      G.addEdge(Inst, Src, EdgeFlow::Memory);
  }

  if (CB)
    addCallEdge(*CB);
}

void RegionGraphBuilder::addCallEdge(const CallBase &CB) {
  G.addEdge(InstNode.lookup(&CB), getOrCreateCalleeNode(CB), EdgeFlow::Call);
}

// Program order inside a block, and terminator -> first instruction of each
// successor, with the successor index as position (0 = taken for br).
// Successors outside the region go to that block's "[exit]" node.
void RegionGraphBuilder::addControlEdges() {
  for (const BasicBlock *BB : Blocks) {
    const Instruction *Prev = nullptr;
    for (const Instruction &I : BB->instructionsWithoutDebug()) {
      if (Prev)
        G.addEdge(InstNode.lookup(Prev), InstNode.lookup(&I),
                  EdgeFlow::Control);
      Prev = &I;
    }

    const Instruction *Term = BB->getTerminator();
    if (!Term)
      continue;
    for (unsigned S = 0, E = Term->getNumSuccessors(); S != E; ++S) {
      const BasicBlock *Succ = Term->getSuccessor(S);
      uint32_t Target;
      if (!RegionBlocks.contains(Succ)) {
        Target = getOrCreateExitNode(Succ);
      } else {
        auto Insts = Succ->instructionsWithoutDebug();
        if (Insts.begin() == Insts.end())
          continue;
        Target = InstNode.lookup(&*Insts.begin());
      }
      G.addEdge(InstNode.lookup(Term), Target, EdgeFlow::Control, S);
    }
  }
}

// Layer 6: bound on the depth of an expression graph; deeper operands are
// cut with a "[complex]" leaf so a large bound cannot bloat the graph.
constexpr unsigned MaxScevDepth = 8;

// Node standing for S as an operand. Leaves reuse the graph's own kinds: a
// constant is a constant node (one per use, as IR constants), an unknown is
// the node of its IR value, so a symbolic bound links to e.g. %n.
uint32_t RegionGraphBuilder::scevOperandNode(const SCEV *S, unsigned Depth) {
  if (const auto *C = dyn_cast<SCEVConstant>(S)) {
    std::string Value = signedDecimal(C->getAPInt());
    std::string Type = typeToString(C->getType());
    return G.addNode(NodeKind::Constant, Type,
                     Opts.EmitFullText ? Type + " " + Value : "",
                     /*Block=*/-1,
                     Opts.ConstantValues ? std::optional(Value)
                                         : std::nullopt);
  }
  if (const auto *U = dyn_cast<SCEVUnknown>(S)) {
    const Value *V = U->getValue();
    if (ValueNode.count(V) || isa<Instruction>(V) || isa<Argument>(V) ||
        isa<GlobalValue>(V))
      return getOrCreateValueNode(V);
    if (const auto *C = dyn_cast<Constant>(V))
      return addConstantNode(C, /*Block=*/-1);
  }
  return getOrCreateScevNode(S, Depth);
}

// One node per distinct expression, operands first by position.
uint32_t RegionGraphBuilder::getOrCreateScevNode(const SCEV *S,
                                                 unsigned Depth) {
  auto It = ScevNode.find(S);
  if (It != ScevNode.end())
    return It->second;
  std::string FullText = Opts.EmitFullText ? printSCEV(S) : "";
  if (Depth >= MaxScevDepth)
    return G.addNode(NodeKind::Scev, "[complex]", std::move(FullText),
                     /*Block=*/-1);

  uint32_t Id = G.addNode(NodeKind::Scev, scevOperator(S, Loops),
                          std::move(FullText), /*Block=*/-1);
  ScevNode[S] = Id;
  for (auto [Pos, Op] : enumerate(S->operands()))
    G.addEdge(scevOperandNode(Op, Depth + 1), Id, EdgeFlow::Scev, Pos);
  return Id;
}

// A trip count (max, multiple) as a constant node, like an i32 constant.
uint32_t RegionGraphBuilder::addCountConstant(unsigned Count) {
  std::string Value = std::to_string(Count);
  return G.addNode(NodeKind::Constant, "i32",
                   Opts.EmitFullText ? "i32 " + Value : "", /*Block=*/-1,
                   Opts.ConstantValues ? std::optional(Value)
                                       : std::nullopt);
}

// Layer 6: recurrences of the graph's loops, and each loop's trip count, as
// expression graphs.
void RegionGraphBuilder::addScalarEvolution() {
  // Each variable that is a recurrence of one of the loops is described by
  // its addrec. Recurrences of subloops are left out.
  for (const BasicBlock *BB : Blocks)
    for (const Instruction &I : BB->instructionsWithoutDebug()) {
      auto It = ValueNode.find(&I);
      if (It == ValueNode.end() || !SE->isSCEVable(I.getType()))
        continue;
      const auto *AR = dyn_cast<SCEVAddRecExpr>(
          SE->getSCEV(const_cast<Instruction *>(&I)));
      // Copy the id first: building the expression can add variable nodes
      // for its unknowns, which invalidates It.
      uint32_t Var = It->second;
      if (AR && is_contained(Loops, AR->getLoop()))
        G.addEdge(getOrCreateScevNode(AR, 0), Var, EdgeFlow::Scev);
    }

  // One trip node per loop: 0 = backedge-taken count, 1 = max trip count,
  // 2 = multiple; it points to that loop's exiting branches.
  for (const Loop *L : Loops) {
    uint32_t Trip = G.addNode(NodeKind::Scev, "trip",
                              Opts.EmitFullText
                                  ? "trip of " +
                                        printValue(L->getHeader(), false)
                                  : "",
                              /*Block=*/-1);
    const SCEV *BTC = SE->getBackedgeTakenCount(L);
    if (!isa<SCEVCouldNotCompute>(BTC))
      G.addEdge(scevOperandNode(BTC, 1), Trip, EdgeFlow::Scev, 0);
    if (unsigned Max = SE->getSmallConstantMaxTripCount(L))
      G.addEdge(addCountConstant(Max), Trip, EdgeFlow::Scev, 1);
    if (unsigned Multiple = SE->getSmallConstantTripMultiple(L);
        Multiple > 1)
      G.addEdge(addCountConstant(Multiple), Trip, EdgeFlow::Scev, 2);
    SmallVector<BasicBlock *, 4> Exiting;
    L->getExitingBlocks(Exiting);
    for (const BasicBlock *BB : Exiting)
      G.addEdge(Trip, InstNode.lookup(BB->getTerminator()), EdgeFlow::Scev);
  }
}

Graph RegionGraphBuilder::build() {
  addInstructionNodes();
  for (const BasicBlock *BB : Blocks)
    for (const Instruction &I : BB->instructionsWithoutDebug())
      addOperandEdges(I);
  addControlEdges();
  if (!Loops.empty() && SE && Opts.ScalarEvolution)
    addScalarEvolution();
  return std::move(G);
}

namespace {

// Graph of Blocks, which hold the IR loops Loops, with one LoopSummary per
// loop and the source loop's location.
Graph buildLoopGraph(const BuilderOptions &Opts,
                     ArrayRef<const BasicBlock *> Blocks,
                     ArrayRef<LoopRef> Loops, ScalarEvolution *SE) {
  const Function &F = *Loops.front().L->getHeader()->getParent();
  SmallVector<const Loop *, 2> IRLoops;
  for (LoopRef R : Loops)
    IRLoops.push_back(R.L);
  RegionGraphBuilder RB(F, Blocks, Opts, IRLoops, SE);
  Graph G = RB.build();

  for (LoopRef R : Loops) {
    LoopSummary Summary;
    Summary.Index = R.Index;
    Summary.Depth = R.L->getLoopDepth();
    // Printed even when EmitFullText is off: it identifies the loop, and
    // unnamed blocks print as their slot number ("%5").
    Summary.Header = RB.printValue(R.L->getHeader(), /*PrintType=*/false);
    Summary.Innermost = R.L->isInnermost();
    if (Opts.LoopFeatures)
      Summary.Hints = loopHints(*R.L);
    if (SE && Opts.ScalarEvolution)
      Summary.Trip = tripInfo(*R.L, *SE);
    G.addLoop(std::move(Summary));
  }
  if (DebugLoc Start = Loops.front().L->getStartLoc())
    G.setSource({Start->getFilename().str(), Start.getLine(), Start.getCol()});
  return G;
}

// Blocks on CFG paths from one of Loops to another, at the level of their
// parent loop: middle.block, scalar.ph... The parent's back edge is not
// followed, so a path cannot go around the parent loop, and blocks of other
// loops are not entered.
void addBlocksBetween(ArrayRef<LoopRef> Loops, const LoopInfo &LI,
                      SmallPtrSetImpl<const BasicBlock *> &Region) {
  const Loop *Parent = Loops.front().L->getParentLoop();
  const BasicBlock *ParentHeader = Parent ? Parent->getHeader() : nullptr;
  auto AtParentLevel = [&](const BasicBlock *BB) {
    return LI.getLoopFor(BB) == Parent;
  };

  SmallPtrSet<const BasicBlock *, 16> After, Before;
  SmallVector<const BasicBlock *, 16> Work;
  for (LoopRef R : Loops) {
    SmallVector<BasicBlock *, 4> Exits;
    R.L->getExitBlocks(Exits);
    append_range(Work, make_filter_range(Exits, AtParentLevel));
  }
  while (!Work.empty()) {
    const BasicBlock *BB = Work.pop_back_val();
    if (After.insert(BB).second)
      for (const BasicBlock *Succ : successors(BB))
        if (Succ != ParentHeader && AtParentLevel(Succ))
          Work.push_back(Succ);
  }

  for (LoopRef R : Loops)
    append_range(Work, make_filter_range(predecessors(R.L->getHeader()),
                                         AtParentLevel));
  while (!Work.empty()) {
    const BasicBlock *BB = Work.pop_back_val();
    if (Before.insert(BB).second && BB != ParentHeader)
      append_range(Work,
                   make_filter_range(predecessors(BB), AtParentLevel));
  }

  for (const BasicBlock *BB : After)
    if (Before.contains(BB))
      Region.insert(BB);
}

} // namespace

std::vector<std::vector<LoopRef>>
perfograph::groupInnermostBySourceLoop(const LoopInfo &LI) {
  std::vector<LoopRef> Innermost;
  uint32_t Index = 0;
  for (const Loop *L : LI.getLoopsInPreorder()) {
    if (L->isInnermost())
      Innermost.push_back({L, Index});
    ++Index;
  }
  if (Innermost.empty())
    return {};

  // Program order: position of the loop header in the function.
  DenseMap<const BasicBlock *, unsigned> Position;
  for (const BasicBlock &BB : *Innermost.front().L->getHeader()->getParent())
    Position[&BB] = Position.size();
  llvm::sort(Innermost, [&](LoopRef A, LoopRef B) {
    return Position[A.L->getHeader()] < Position[B.L->getHeader()];
  });

  // DILocations are uniqued, so copies of a loop share the pointer, while
  // copies inlined at different call sites differ in their inlinedAt.
  std::vector<std::vector<LoopRef>> Groups;
  DenseMap<const DILocation *, size_t> GroupOf;
  for (LoopRef R : Innermost) {
    if (const DILocation *Loc = R.L->getStartLoc().get()) {
      auto [It, New] = GroupOf.try_emplace(Loc, Groups.size());
      if (!New) {
        Groups[It->second].push_back(R);
        continue;
      }
    }
    Groups.push_back({R});
  }
  return Groups;
}

Graph GraphBuilder::build(const Function &F) const {
  SmallVector<const BasicBlock *, 32> Blocks;
  for (const BasicBlock &BB : F)
    Blocks.push_back(&BB);
  return RegionGraphBuilder(F, Blocks, Opts).build();
}

Graph GraphBuilder::build(LoopRef Loop, ScalarEvolution *SE) const {
  SmallVector<const BasicBlock *, 32> Blocks(Loop.L->getBlocks().begin(),
                                             Loop.L->getBlocks().end());
  return buildLoopGraph(Opts, Blocks, Loop, SE);
}

Graph GraphBuilder::build(const std::vector<LoopRef> &Loops,
                          const LoopInfo &LI, ScalarEvolution *SE) const {
  assert(!Loops.empty() && "no loops to build a graph from");
  SmallPtrSet<const BasicBlock *, 32> Region;
  for (LoopRef R : Loops)
    Region.insert(R.L->block_begin(), R.L->block_end());
  if (Loops.size() > 1)
    addBlocksBetween(Loops, LI, Region);

  // In function order, which follows the vectorizer's layout: vector body,
  // middle block, scalar remainder.
  SmallVector<const BasicBlock *, 32> Blocks;
  for (const BasicBlock &BB : *Loops.front().L->getHeader()->getParent())
    if (Region.contains(&BB))
      Blocks.push_back(&BB);
  return buildLoopGraph(Opts, Blocks, Loops, SE);
}
