//===- LoopFeaturePrinter.cpp - Per-loop static feature dumper ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Computes the per-innermost-loop static-feature vector used for building
// loop-unroll training data: the mLOOP feature set (Zheng et al., NAS'24),
// shape/instruction-mix/data-flow/context extras, arithmetic-intensity and
// loop-carried-dependence extras, and TTI-based cost extras. See
// LoopFeaturePrinter.h, LoopSampleBuilder.h and MLLoopUnrollPass.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopFeaturePrinter.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/CodeMetrics.h"
#include "llvm/Analysis/IVDescriptors.h"
#include "llvm/Analysis/LoopAccessAnalysis.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/ProfileSummaryInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Transforms/Scalar/LoopIDStamper.h"
#include "llvm/Transforms/Utils/LoopPeel.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Transforms/Utils/UnrollLoop.h"

#include <array>
#include <optional>
#include <string>
#include <vector>

using namespace llvm;

#define DEBUG_TYPE "loop-feature-printer"

namespace {

bool isFloatOp(const Instruction &I) {
  if (I.getType()->isFPOrFPVectorTy())
    return true;
  switch (I.getOpcode()) {
  case Instruction::FAdd:
  case Instruction::FSub:
  case Instruction::FMul:
  case Instruction::FDiv:
  case Instruction::FRem:
  case Instruction::FNeg:
  case Instruction::FPToSI:
  case Instruction::FPToUI:
  case Instruction::FCmp:
    return true;
  default:
    return false;
  }
}

bool isIntArithOp(const Instruction &I) {
  switch (I.getOpcode()) {
  case Instruction::Add:
  case Instruction::Sub:
  case Instruction::Mul:
  case Instruction::UDiv:
  case Instruction::SDiv:
  case Instruction::URem:
  case Instruction::SRem:
  case Instruction::Shl:
  case Instruction::LShr:
  case Instruction::AShr:
  case Instruction::And:
  case Instruction::Or:
  case Instruction::Xor:
    return true;
  default:
    return false;
  }
}

bool isDivRemOp(const Instruction &I) {
  switch (I.getOpcode()) {
  case Instruction::UDiv:
  case Instruction::SDiv:
  case Instruction::URem:
  case Instruction::SRem:
  case Instruction::FDiv:
  case Instruction::FRem:
    return true;
  default:
    return false;
  }
}

bool isMemoryOp(const Instruction &I) {
  return isa<LoadInst>(I) || isa<StoreInst>(I) || isa<AtomicRMWInst>(I) ||
         isa<AtomicCmpXchgInst>(I) || isa<MemIntrinsic>(I);
}

const Value *memPointerOperand(const Instruction &I) {
  if (auto *LI = dyn_cast<LoadInst>(&I))
    return LI->getPointerOperand();
  if (auto *SI = dyn_cast<StoreInst>(&I))
    return SI->getPointerOperand();
  if (auto *RMW = dyn_cast<AtomicRMWInst>(&I))
    return RMW->getPointerOperand();
  if (auto *CX = dyn_cast<AtomicCmpXchgInst>(&I))
    return CX->getPointerOperand();
  return nullptr;
}

// Trip count LLVM's heuristic would use: an exact small constant if known,
// else the small constant upper bound, else a profile/branch-weight
// estimate, else 0. Mirrors mLOOP's "estimated number of loop runs".
unsigned representativeTripCount(ScalarEvolution &SE, Loop &L) {
  if (unsigned TC = SE.getSmallConstantTripCount(&L))
    return TC;
  if (unsigned MaxTC = SE.getSmallConstantMaxTripCount(&L))
    return MaxTC;
  if (std::optional<unsigned> Est = getLoopEstimatedTripCount(&L))
    return *Est;
  return 0;
}

// Lane count for arithmetic-intensity weighting: a vector type contributes
// one unit per lane, a scalar type contributes one.
unsigned lanesOf(Type *Ty) {
  if (auto *VT = dyn_cast<VectorType>(Ty))
    return VT->getElementCount().getKnownMinValue();
  return 1;
}

// FP-op weight for arithmetic intensity: a multiply-add (fma/fmuladd)
// counts as 2, any other FP arithmetic opcode or FP-result intrinsic
// counts as 1, everything else is 0. Independent of isFloatOp above, which
// doesn't weight fma specially and also counts casts/compares that aren't
// "arithmetic" here.
unsigned fpOpWeight(const Instruction &I) {
  switch (I.getOpcode()) {
  case Instruction::FAdd:
  case Instruction::FSub:
  case Instruction::FMul:
  case Instruction::FDiv:
  case Instruction::FRem:
  case Instruction::FNeg:
    return 1;
  default:
    break;
  }
  if (const auto *II = dyn_cast<IntrinsicInst>(&I)) {
    switch (II->getIntrinsicID()) {
    case Intrinsic::fma:
    case Intrinsic::fmuladd:
      return 2;
    default:
      return I.getType()->isFPOrFPVectorTy() ? 1 : 0;
    }
  }
  return 0;
}

// A single load/store-like memory access: its accessed type (for byte
// size), its pointer (for access-pattern classification), whether it
// reads or writes, and whether it's one of the llvm.masked.* intrinsics
// rather than a plain load/store. MemIntrinsics (memcpy/memmove/memset)
// are handled separately by the caller and never classified here.
struct MemAccessInfo {
  Type *AccessedTy;
  Value *Ptr;
  bool IsLoad;
  bool IsMasked;
};

std::optional<MemAccessInfo> classifyMemAccess(Instruction &I) {
  if (auto *LI = dyn_cast<LoadInst>(&I))
    return MemAccessInfo{LI->getType(), LI->getPointerOperand(), true, false};
  if (auto *SI = dyn_cast<StoreInst>(&I))
    return MemAccessInfo{SI->getValueOperand()->getType(),
                         SI->getPointerOperand(), false, false};
  auto *II = dyn_cast<IntrinsicInst>(&I);
  if (!II)
    return std::nullopt;
  switch (II->getIntrinsicID()) {
  case Intrinsic::masked_load:
  case Intrinsic::masked_expandload:
  case Intrinsic::masked_gather:
    // Pointer is operand 0 for all three; for gather it's a vector of
    // pointers, made Irregular below since it isn't SCEVable.
    return MemAccessInfo{II->getType(), II->getArgOperand(0), true, true};
  case Intrinsic::masked_store:
  case Intrinsic::masked_compressstore:
  case Intrinsic::masked_scatter:
    // Data operand is 0, pointer (or vector of pointers) is operand 1.
    return MemAccessInfo{II->getArgOperand(0)->getType(),
                         II->getArgOperand(1), false, true};
  default:
    return std::nullopt;
  }
}

enum class AccessPattern { Invariant, UnitStride, Strided, Irregular };

// Classifies Ptr's access pattern from its SCEV, relative to L. AccessedTy
// gives the per-access store size a unit stride is compared against.
AccessPattern classifyAccessPattern(ScalarEvolution &SE, Loop &L, Value *Ptr,
                                    Type *AccessedTy, const DataLayout &DL) {
  if (!SE.isSCEVable(Ptr->getType()))
    return AccessPattern::Irregular; // e.g. a gather/scatter's vector of ptrs
  const SCEV *S = SE.getSCEV(Ptr);
  if (SE.isLoopInvariant(S, &L))
    return AccessPattern::Invariant;
  const auto *AR = dyn_cast<SCEVAddRecExpr>(S);
  if (!AR || AR->getLoop() != &L)
    return AccessPattern::Irregular;
  const auto *Step = dyn_cast<SCEVConstant>(AR->getStepRecurrence(SE));
  if (!Step)
    return AccessPattern::Irregular;
  uint64_t StoreSize = DL.getTypeStoreSize(AccessedTy).getKnownMinValue();
  uint64_t StepAbs = Step->getAPInt().abs().getLimitedValue();
  return StepAbs == StoreSize ? AccessPattern::UnitStride
                              : AccessPattern::Strided;
}

// How often BB runs per iteration of L: its block frequency relative to the
// header's, since the header runs exactly once per iteration.
double iterationWeight(const BasicBlock &BB, const Loop &L,
                       BlockFrequencyInfo &BFI) {
  uint64_t HeaderFreq = BFI.getBlockFreq(L.getHeader()).getFrequency();
  if (HeaderFreq == 0)
    return 1.0;
  return static_cast<double>(BFI.getBlockFreq(&BB).getFrequency()) /
         HeaderFreq;
}

// Unroll factors the per-factor features are emitted for (1 is the rolled
// loop itself). Must match hedatu's dataset_utils.UNROLL_FACTORS.
constexpr std::array<unsigned, 6> CandidateFactors = {2, 4, 8, 16, 32, 64};

// Element-type classes of memory accesses, for the per-type counts IR2Vec
// cannot see (it reduces every store to VoidTy and every GEP to PointerTy).
constexpr std::array<StringLiteral, 8> ElemClassNames = {
    "i8", "i16", "i32", "i64", "f32", "f64", "ptr", "other"};

unsigned elemClassOf(Type *Ty) {
  Type *Elem = Ty->getScalarType();
  if (Elem->isPointerTy())
    return 6;
  if (Elem->isFloatTy())
    return 4;
  if (Elem->isDoubleTy())
    return 5;
  if (auto *IT = dyn_cast<IntegerType>(Elem)) {
    switch (IT->getBitWidth()) {
    case 8:
      return 0;
    case 16:
      return 1;
    case 32:
      return 2;
    case 64:
      return 3;
    }
  }
  return 7;
}

// What -O3's LoopUnrollPass would do to a loop; see computeO3UnrollDecision.
struct O3UnrollDecision {
  bool Eligible = false;
  unsigned Count = 1;
  bool Full = false;
  bool Runtime = false;
  unsigned PeelCount = 0;
  uint64_t RolledSize = 0;
  uint64_t UnrolledSize = 0;
  /// Per CandidateFactors: unrolled size below UP.PartialThreshold.
  std::array<bool, CandidateFactors.size()> FitsPartial = {};
};

// Mirrors tryToUnrollLoop's setup and early exits up to computeUnrollCount,
// minus its llvm.loop.unroll.disable and OnlyWhenForced checks: the training
// compile gets both from -fno-unroll-loops, the -O3 reference compile does
// not. Read-only: only cost analysis, no transformation.
O3UnrollDecision computeO3UnrollDecision(Loop &L, ScalarEvolution &SE,
                                         const TargetTransformInfo &TTI,
                                         const UnrollFeatureAnalyses &UA) {
  O3UnrollDecision D;
  // The caller puts L into this form first, as LoopUnrollPass::run does
  // (see LoopSampleBuilder's addUnrollFeatures); analyzeLoopUnrollCost
  // asserts on anything else, so a loop simplifyLoop could not fix is left
  // out.
  if (!L.isLoopSimplifyForm() || !L.isLCSSAForm(UA.DT))
    return D;

  // LoopUnrollPass only hands BFI to the preferences with a profile.
  BlockFrequencyInfo *BFI =
      UA.PSI && UA.PSI->hasProfileSummary() ? &UA.BFI : nullptr;
  TargetTransformInfo::UnrollingPreferences UP = gatherUnrollingPreferences(
      &L, SE, TTI, BFI, UA.PSI, UA.ORE, /*OptLevel=*/3, std::nullopt,
      std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  TargetTransformInfo::PeelingPreferences PP = gatherPeelingPreferences(
      &L, SE, TTI, std::nullopt, std::nullopt, /*UnrollingSpecficValues=*/true);

  bool OptForSize = L.getHeader()->getParent()->hasOptSize();
  if (UP.Threshold == 0 && (!UP.Partial || UP.PartialThreshold == 0) &&
      !OptForSize)
    return D;

  SmallPtrSet<const Value *, 32> EphValues;
  CodeMetrics::collectEphemeralValues(&L, &UA.AC, EphValues);
  UnrollCostEstimator UCE(&L, TTI, EphValues, UP.BEInsns);
  if (!UCE.canUnroll() || UCE.NumInlineCandidates != 0)
    return D;
  D.RolledSize = UCE.getRolledLoopSize();
  for (auto [I, K] : enumerate(CandidateFactors))
    D.FitsPartial[I] = UCE.getUnrolledLoopSize(UP, K) < UP.PartialThreshold;
  if (OptForSize)
    UP.Threshold = std::max<unsigned>(UP.Threshold, D.RolledSize + 1);

  unsigned TripCount = 0;
  unsigned TripMultiple = 1;
  SmallVector<BasicBlock *, 8> ExitingBlocks;
  L.getExitingBlocks(ExitingBlocks);
  for (BasicBlock *ExitingBlock : ExitingBlocks)
    if (unsigned TC = SE.getSmallConstantTripCount(&L, ExitingBlock))
      if (!TripCount || TC < TripCount)
        TripCount = TripMultiple = TC;
  if (!TripCount) {
    BasicBlock *ExitingBlock = L.getLoopLatch();
    if (!ExitingBlock || !L.isLoopExiting(ExitingBlock))
      ExitingBlock = L.getExitingBlock();
    if (ExitingBlock)
      TripMultiple = SE.getSmallConstantTripMultiple(&L, ExitingBlock);
  }
  UP.AllowRemainder &= UCE.ConvergenceAllowsRuntime;

  unsigned MaxTripCount = 0;
  bool MaxOrZero = false;
  if (!TripCount) {
    MaxTripCount = SE.getSmallConstantMaxTripCount(&L);
    MaxOrZero = SE.isBackedgeTakenCountMaxOrZero(&L);
  }

  bool UseUpperBound = false;
  computeUnrollCount(&L, TTI, UA.DT, &UA.LI, &UA.AC, SE, EphValues, &UA.ORE,
                     TripCount, MaxTripCount, MaxOrZero, TripMultiple, UCE, UP,
                     PP, UseUpperBound);
  UP.Runtime &= UCE.ConvergenceAllowsRuntime;

  D.Eligible = true;
  D.PeelCount = PP.PeelCount;
  D.Count = std::max(UP.Count, 1u);
  unsigned FullTripCount = UseUpperBound ? MaxTripCount : TripCount;
  D.Full = FullTripCount && D.Count == FullTripCount;
  D.Runtime = D.Count > 1 && !TripCount && !D.Full && UP.Runtime;
  D.UnrolledSize = D.Count > 1 ? UCE.getUnrolledLoopSize(UP) : D.RolledSize;
  return D;
}

// TTI throughput cost of L's loop control: the latch's branch, the compare
// it tests and every induction's increment -- what unrolling by k runs once
// per k source iterations instead of k times.
double loopControlCost(Loop &L, ScalarEvolution &SE,
                       const TargetTransformInfo &TTI) {
  BasicBlock *Latch = L.getLoopLatch();
  auto *Br = Latch ? dyn_cast<BranchInst>(Latch->getTerminator()) : nullptr;
  if (!Br)
    return 0;
  SmallPtrSet<Instruction *, 8> Control;
  Control.insert(Br);
  if (Br->isConditional())
    if (auto *Cond = dyn_cast<Instruction>(Br->getCondition()))
      if (L.contains(Cond))
        Control.insert(Cond);
  // isInductionPHI needs a preheader; see computeFeatures.
  if (L.getLoopPreheader()) {
    for (PHINode &Phi : L.getHeader()->phis()) {
      InductionDescriptor ID;
      if (!InductionDescriptor::isInductionPHI(&Phi, &L, &SE, ID))
        continue;
      if (auto *Inc = dyn_cast<Instruction>(Phi.getIncomingValueForBlock(Latch)))
        if (L.contains(Inc))
          Control.insert(Inc);
    }
  }
  double Cost = 0;
  for (Instruction *I : Control) {
    InstructionCost C =
        TTI.getInstructionCost(I, TargetTransformInfo::TCK_RecipThroughput);
    if (C.isValid())
      Cost += static_cast<double>(C.getValue());
  }
  return Cost;
}

// Strides of L's memory accesses, from their pointers' SCEVs.
struct StrideStats {
  double MinBytes = 0;
  double MaxBytes = 0;
  double NumSymbolic = 0;
  // Bytes per iteration of the accesses whose address changes with L.
  double NonInvariantBytes = 0;
};

StrideStats computeStrideStats(Loop &L, ScalarEvolution &SE,
                               const DataLayout &DL) {
  StrideStats S;
  bool HaveConstant = false;
  for (BasicBlock *BB : L.blocks()) {
    for (Instruction &I : BB->instructionsWithoutDebug()) {
      std::optional<MemAccessInfo> MA = classifyMemAccess(I);
      if (!MA)
        continue;
      double Bytes = DL.getTypeStoreSize(MA->AccessedTy).getKnownMinValue();
      if (!SE.isSCEVable(MA->Ptr->getType())) {
        S.NonInvariantBytes += Bytes;
        continue;
      }
      const SCEV *Ptr = SE.getSCEV(MA->Ptr);
      if (SE.isLoopInvariant(Ptr, &L))
        continue;
      S.NonInvariantBytes += Bytes;
      const auto *AR = dyn_cast<SCEVAddRecExpr>(Ptr);
      if (!AR || AR->getLoop() != &L)
        continue;
      const auto *Step = dyn_cast<SCEVConstant>(AR->getStepRecurrence(SE));
      if (!Step) {
        ++S.NumSymbolic;
        continue;
      }
      double Stride = Step->getAPInt().abs().getLimitedValue();
      S.MinBytes = HaveConstant ? std::min(S.MinBytes, Stride) : Stride;
      S.MaxBytes = std::max(S.MaxBytes, Stride);
      HaveConstant = true;
    }
  }
  return S;
}

// Whether SCEV \p S mentions a value of kind T (an Argument, a LoadInst...).
template <typename T> bool scevDependsOn(const SCEV *S) {
  return SCEVExprContains(S, [](const SCEV *E) {
    const auto *U = dyn_cast<SCEVUnknown>(E);
    return U && isa<T>(U->getValue());
  });
}

} // namespace

// Declared in LoopFeaturePrinter.h (not in the anonymous namespace above)
// so MLLoopUnrollPass.cpp can call it directly for live inference, rather
// than duplicating this computation -- see the header comment. Still free
// to call the small helpers above: they stay anonymous-namespace-local
// (internal linkage), but remain visible to any function defined later in
// this same translation unit.
namespace llvm {
FeatureRow computeFeatures(Loop &L, ScalarEvolution &SE,
                           const TargetTransformInfo &TTI) {
  const Function &F = *L.getHeader()->getParent();
  const DataLayout &DL = L.getHeader()->getDataLayout();

  double NumInstr = 0, NumFloatOps = 0, NumPhis = 0, NumBranches = 0;
  double NumCalls = 0, NumOperands = 0, NumMemoryOps = 0, NumUses = 0;
  double NumLoads = 0, NumStores = 0, NumGep = 0, NumIntArith = 0;
  double NumDivRem = 0, NumCast = 0, NumSelect = 0, NumCmp = 0;
  double NumVectorOps = 0, NumIntrinsicCalls = 0, NumIndirectCalls = 0;
  double NumVolatileMem = 0, NumAtomic = 0, MaxResultUses = 0;
  double EndsWithUnreachable = 0, EndsWithReturn = 0;
  double EndsWithCondBranch = 0, EndsWithBranch = 0;
  double NumPreds = 0, NumSucc = 0;
  double NumMaskedMemOps = 0;
  double FpOps = 0, IntOps = 0;
  double BytesLoaded = 0, BytesStored = 0, BytesStreamed = 0;
  double NumInvariantAccesses = 0, NumUnitStrideAccesses = 0;
  double NumStridedAccesses = 0, NumIrregularAccesses = 0;
  double TTIThroughputCost = 0, TTISizeCost = 0, NumInvalidTTICosts = 0;

  SmallSet<int, 8> Predicates;
  SmallPtrSet<const Value *, 16> MemBases;
  SmallPtrSet<const Value *, 32> LiveInInsts;
  SmallPtrSet<const Value *, 16> LiveInArgs;
  unsigned LiveOut = 0;

  for (BasicBlock *BB : L.blocks()) {
    NumPreds += pred_size(BB);
    NumSucc += succ_size(BB);

    const Instruction *Term = BB->getTerminator();
    if (isa<UnreachableInst>(Term))
      ++EndsWithUnreachable;
    else if (isa<ReturnInst>(Term))
      ++EndsWithReturn;
    else if (const auto *BI = dyn_cast<BranchInst>(Term)) {
      if (BI->isConditional())
        ++EndsWithCondBranch;
      else
        ++EndsWithBranch;
    }

    for (Instruction &I : *BB) {
      if (I.isDebugOrPseudoInst())
        continue;
      ++NumInstr;
      NumOperands += I.getNumOperands();
      NumUses += I.getNumUses();
      MaxResultUses = std::max<double>(MaxResultUses, I.getNumUses());

      if (isa<PHINode>(I))
        ++NumPhis;
      if (isa<BranchInst>(I))
        ++NumBranches;
      if (I.getType()->isVectorTy())
        ++NumVectorOps;
      if (isFloatOp(I))
        ++NumFloatOps;
      if (isIntArithOp(I))
        ++NumIntArith;
      if (isDivRemOp(I))
        ++NumDivRem;
      if (isa<CastInst>(I))
        ++NumCast;
      if (isa<SelectInst>(I))
        ++NumSelect;
      if (isa<GetElementPtrInst>(I))
        ++NumGep;
      if (const auto *Cmp = dyn_cast<CmpInst>(&I)) {
        ++NumCmp;
        Predicates.insert(static_cast<int>(Cmp->getPredicate()));
      }

      if (const auto *CB = dyn_cast<CallBase>(&I)) {
        if (isa<IntrinsicInst>(CB))
          ++NumIntrinsicCalls;
        else {
          ++NumCalls;
          if (CB->isIndirectCall())
            ++NumIndirectCalls;
        }
      }

      if (isMemoryOp(I)) {
        ++NumMemoryOps;
        if (isa<LoadInst>(I))
          ++NumLoads;
        if (isa<StoreInst>(I))
          ++NumStores;
        if (const Value *P = memPointerOperand(I))
          MemBases.insert(getUnderlyingObject(P));
      }
      if (const auto *LI = dyn_cast<LoadInst>(&I)) {
        if (LI->isVolatile())
          ++NumVolatileMem;
        if (LI->isAtomic())
          ++NumAtomic;
      } else if (const auto *SI = dyn_cast<StoreInst>(&I)) {
        if (SI->isVolatile())
          ++NumVolatileMem;
        if (SI->isAtomic())
          ++NumAtomic;
      } else if (isa<AtomicRMWInst>(I) || isa<AtomicCmpXchgInst>(I) ||
                 isa<FenceInst>(I)) {
        ++NumAtomic;
      }

      // Register-pressure proxies: operands defined outside the loop
      // (live-in), and results used outside it (live-out).
      for (const Use &Op : I.operands()) {
        if (const auto *OpI = dyn_cast<Instruction>(Op.get())) {
          if (!L.contains(OpI->getParent()))
            LiveInInsts.insert(OpI);
        } else if (isa<Argument>(Op.get())) {
          LiveInArgs.insert(Op.get());
        }
      }
      for (const User *U : I.users()) {
        if (const auto *UI = dyn_cast<Instruction>(U)) {
          if (!L.contains(UI->getParent())) {
            ++LiveOut;
            break;
          }
        }
      }

      // Arithmetic intensity: weighted FP/int op counts, bytes moved and
      // access pattern per memory access, from the pointer's SCEV.
      if (unsigned W = fpOpWeight(I))
        FpOps += W * lanesOf(I.getType());
      if (isIntArithOp(I))
        IntOps += lanesOf(I.getType());

      if (std::optional<MemAccessInfo> MA = classifyMemAccess(I)) {
        if (MA->IsMasked)
          ++NumMaskedMemOps;
        uint64_t Bytes =
            DL.getTypeStoreSize(MA->AccessedTy).getKnownMinValue();
        if (MA->IsLoad)
          BytesLoaded += Bytes;
        else
          BytesStored += Bytes;
        switch (classifyAccessPattern(SE, L, MA->Ptr, MA->AccessedTy, DL)) {
        case AccessPattern::Invariant:
          ++NumInvariantAccesses;
          break;
        case AccessPattern::UnitStride:
          ++NumUnitStrideAccesses;
          BytesStreamed += Bytes;
          break;
        case AccessPattern::Strided:
          ++NumStridedAccesses;
          BytesStreamed += Bytes;
          break;
        case AccessPattern::Irregular:
          ++NumIrregularAccesses;
          BytesStreamed += Bytes;
          break;
        }
      } else if (const auto *MI = dyn_cast<MemIntrinsic>(&I)) {
        // No access pattern for these (not one of the four buckets above).
        // A transfer (memcpy/memmove) reads and writes; memset only writes.
        if (std::optional<APInt> Len = MI->getLengthInBytes()) {
          uint64_t Bytes = Len->getLimitedValue();
          if (isa<MemTransferInst>(MI))
            BytesLoaded += Bytes;
          BytesStored += Bytes;
          BytesStreamed += Bytes;
        }
      }

      // Target cost, skipping (and counting) whatever TTI can't cost.
      InstructionCost RTCost =
          TTI.getInstructionCost(&I, TargetTransformInfo::TCK_RecipThroughput);
      if (RTCost.isValid())
        TTIThroughputCost += static_cast<double>(RTCost.getValue());
      else
        ++NumInvalidTTICosts;
      InstructionCost SizeCost =
          TTI.getInstructionCost(&I, TargetTransformInfo::TCK_CodeSize);
      if (SizeCost.isValid())
        TTISizeCost += static_cast<double>(SizeCost.getValue());
      else
        ++NumInvalidTTICosts;
    }
  }

  SmallVector<BasicBlock *, 4> Scratch;
  L.getExitingBlocks(Scratch);
  double NumExiting = Scratch.size();
  Scratch.clear();
  L.getExitBlocks(Scratch);
  double NumExit = Scratch.size();
  Scratch.clear();
  L.getLoopLatches(Scratch);
  double NumLatches = Scratch.size();

  double NumHeaderPhis = 0;
  double NumReductionPhis = 0, NumFPReductions = 0;
  double NumInductionPhis = 0, NumOtherRecurrences = 0;
  // Both isReductionPHI and isInductionPHI read the incoming value from
  // the loop's preheader unconditionally -- with no preheader (a loop not
  // in simplify form at this pipeline point) that's an invalid-block
  // assertion inside PHINode::getIncomingValueForBlock, not a graceful
  // "false". Leave such a loop's phis unclassified instead of crashing.
  bool CanClassifyPhis = L.getLoopPreheader() != nullptr;
  for (PHINode &Phi : L.getHeader()->phis()) {
    ++NumHeaderPhis;

    RecurrenceDescriptor RD;
    InductionDescriptor ID;
    if (!CanClassifyPhis) {
      ++NumOtherRecurrences;
    } else if (RecurrenceDescriptor::isReductionPHI(&Phi, &L, RD)) {
      ++NumReductionPhis;
      if (RecurrenceDescriptor::isFloatingPointRecurrenceKind(
              RD.getRecurrenceKind()))
        ++NumFPReductions;
    } else if (InductionDescriptor::isInductionPHI(&Phi, &L, &SE, ID)) {
      ++NumInductionPhis;
    } else {
      ++NumOtherRecurrences;
    }
  }

  double NumSiblings = 0;
  if (Loop *Parent = L.getParentLoop())
    NumSiblings = Parent->getSubLoops().size() - 1;

  double ParentTripCount = 0;
  if (Loop *Parent = L.getParentLoop())
    ParentTripCount = representativeTripCount(SE, *Parent);

  const SCEV *BEC = SE.getBackedgeTakenCount(&L);
  double BackedgeComputable = !isa<SCEVCouldNotCompute>(BEC);
  double TripCountKnown = SE.getSmallConstantTripCount(&L) != 0;
  double TripCountMax = SE.getSmallConstantMaxTripCount(&L);
  double TripMultiple = SE.getSmallConstantTripMultiple(&L);
  double EstTripCount = getLoopEstimatedTripCount(&L).value_or(0);

  std::optional<int> UnrollCount =
      getOptionalIntLoopAttribute(&L, "llvm.loop.unroll.count");

  FeatureRow R;
  auto Add = [&](StringRef Name, double V) { R.emplace_back(Name, V); };

  // --- mLOOP (Zheng et al., NAS'24, Table I) ---
  Add("num_instr", NumInstr);
  Add("num_float_ops", NumFloatOps);
  Add("num_phis", NumPhis);
  Add("num_branches", NumBranches);
  Add("num_calls", NumCalls);
  Add("num_operands", NumOperands);
  Add("num_preds", NumPreds);
  Add("num_memory_ops", NumMemoryOps);
  Add("num_succ", NumSucc);
  Add("num_unique_predicates", Predicates.size());
  Add("ends_with_unreachable", EndsWithUnreachable);
  Add("trip_count", representativeTripCount(SE, L));
  Add("ends_with_return", EndsWithReturn);
  Add("num_uses", NumUses);
  Add("ends_with_cond_branch", EndsWithCondBranch);
  Add("num_blocks_in_lp", L.getNumBlocks());
  Add("ends_with_branch", EndsWithBranch);
  Add("loop_depth", L.getLoopDepth());

  // --- loop-shape extras ---
  Add("num_exiting_blocks", NumExiting);
  Add("num_exit_blocks", NumExit);
  Add("num_latches", NumLatches);
  Add("num_header_phis", NumHeaderPhis);
  Add("is_rotated_form", L.isRotatedForm());
  Add("is_loop_simplify_form", L.isLoopSimplifyForm());
  Add("has_dedicated_exits", L.hasDedicatedExits());

  // --- trip-count / SCEV extras ---
  Add("trip_count_known", TripCountKnown);
  Add("trip_count_max", TripCountMax);
  Add("trip_multiple", TripMultiple);
  Add("backedge_computable", BackedgeComputable);
  Add("estimated_trip_count", EstTripCount);
  Add("parent_trip_count", ParentTripCount);

  // --- instruction-mix extras ---
  Add("num_loads", NumLoads);
  Add("num_stores", NumStores);
  Add("num_gep", NumGep);
  Add("num_int_arith_ops", NumIntArith);
  Add("num_div_rem_ops", NumDivRem);
  Add("num_cast_ops", NumCast);
  Add("num_select", NumSelect);
  Add("num_cmp_ops", NumCmp);
  Add("num_vector_ops", NumVectorOps);
  Add("num_intrinsic_calls", NumIntrinsicCalls);
  Add("num_indirect_calls", NumIndirectCalls);
  Add("num_volatile_mem_ops", NumVolatileMem);
  Add("num_atomic_ops", NumAtomic);
  Add("num_masked_mem_ops", NumMaskedMemOps);

  // --- data-flow / register-pressure extras ---
  Add("num_live_in_insts", LiveInInsts.size());
  Add("num_live_in_args", LiveInArgs.size());
  Add("num_live_out_values", LiveOut);
  Add("num_distinct_mem_bases", MemBases.size());
  Add("max_result_uses", MaxResultUses);

  // --- context extras ---
  Add("num_sibling_loops", NumSiblings);
  Add("in_optsize_function", F.hasOptSize() || F.hasMinSize());
  Add("has_unroll_enable",
      getBooleanLoopAttribute(&L, "llvm.loop.unroll.enable"));
  Add("has_unroll_disable",
      getBooleanLoopAttribute(&L, "llvm.loop.unroll.disable"));
  Add("explicit_unroll_count", UnrollCount.value_or(0));
  Add("has_vectorize_enable",
      getBooleanLoopAttribute(&L, "llvm.loop.vectorize.enable"));
  Add("is_already_vectorized",
      getBooleanLoopAttribute(&L, "llvm.loop.isvectorized"));

  // --- arithmetic intensity ---
  Add("fp_ops", FpOps);
  Add("int_ops", IntOps);
  Add("bytes_loaded", BytesLoaded);
  Add("bytes_stored", BytesStored);
  Add("num_invariant_accesses", NumInvariantAccesses);
  Add("num_unit_stride_accesses", NumUnitStrideAccesses);
  Add("num_strided_accesses", NumStridedAccesses);
  Add("num_irregular_accesses", NumIrregularAccesses);
  Add("bytes_streamed", BytesStreamed);

  // --- loop-carried dependences ---
  Add("num_reduction_phis", NumReductionPhis);
  Add("num_fp_reductions", NumFPReductions);
  Add("num_induction_phis", NumInductionPhis);
  Add("num_other_recurrences", NumOtherRecurrences);

  // --- target cost ---
  Add("tti_throughput_cost", TTIThroughputCost);
  Add("tti_size_cost", TTISizeCost);
  Add("num_invalid_tti_costs", NumInvalidTTICosts);

  return R;
}

FeatureRow computeUnrollFeatures(Loop &L, ScalarEvolution &SE,
                                 const TargetTransformInfo &TTI,
                                 const UnrollFeatureAnalyses &UA) {
  const DataLayout &DL = L.getHeader()->getDataLayout();

  double Instrs = 0, Loads = 0, Stores = 0, BytesLoaded = 0, BytesStored = 0;
  double FpOps = 0, IntOps = 0, Branches = 0, TTIThroughput = 0;
  // [is load][element class][is vector], block-frequency weighted.
  double MemByType[2][ElemClassNames.size()][2] = {};
  for (BasicBlock *BB : L.blocks()) {
    double W = iterationWeight(*BB, L, UA.BFI);
    for (Instruction &I : BB->instructionsWithoutDebug()) {
      Instrs += W;
      if (isa<LoadInst>(I))
        Loads += W;
      if (isa<StoreInst>(I))
        Stores += W;
      if (isa<BranchInst>(I))
        Branches += W;
      if (unsigned FpW = fpOpWeight(I))
        FpOps += W * FpW * lanesOf(I.getType());
      if (isIntArithOp(I))
        IntOps += W * lanesOf(I.getType());
      if (std::optional<MemAccessInfo> MA = classifyMemAccess(I)) {
        double Bytes = DL.getTypeStoreSize(MA->AccessedTy).getKnownMinValue();
        (MA->IsLoad ? BytesLoaded : BytesStored) += W * Bytes;
        MemByType[MA->IsLoad][elemClassOf(MA->AccessedTy)]
                 [MA->AccessedTy->isVectorTy()] += W;
      } else if (const auto *MI = dyn_cast<MemIntrinsic>(&I)) {
        if (std::optional<APInt> Len = MI->getLengthInBytes()) {
          double Bytes = Len->getLimitedValue();
          if (isa<MemTransferInst>(MI))
            BytesLoaded += W * Bytes;
          BytesStored += W * Bytes;
        }
      }
      InstructionCost Cost =
          TTI.getInstructionCost(&I, TargetTransformInfo::TCK_RecipThroughput);
      if (Cost.isValid())
        TTIThroughput += W * static_cast<double>(Cost.getValue());
    }
  }

  O3UnrollDecision D = computeO3UnrollDecision(L, SE, TTI, UA);
  double ControlCost = loopControlCost(L, SE, TTI);
  StrideStats Strides = computeStrideStats(L, SE, DL);
  unsigned TripCount = SE.getSmallConstantTripCount(&L);
  const SCEV *BEC = SE.getBackedgeTakenCount(&L);
  bool BECComputable = !isa<SCEVCouldNotCompute>(BEC);

  FeatureRow R;
  auto Add = [&](StringRef Name, double V) { R.emplace_back(Name, V); };

  // --- vectorization decisions ---
  Add("vf", getHedatuLoopVF(L).value_or(1));
  Add("ic", getHedatuLoopIC(L).value_or(1));

  // --- block-frequency-weighted resource use per iteration ---
  Add("instrs_per_iter", Instrs);
  Add("loads_per_iter", Loads);
  Add("stores_per_iter", Stores);
  Add("bytes_loaded_per_iter", BytesLoaded);
  Add("bytes_stored_per_iter", BytesStored);
  Add("fp_ops_per_iter", FpOps);
  Add("int_ops_per_iter", IntOps);
  Add("branches_per_iter", Branches);
  Add("tti_throughput_per_iter", TTIThroughput);

  // --- memory accesses by element type, per iteration ---
  // "<load|store>_<elem>_<scalar|vector>"; static so the StringRefs outlive
  // this call.
  static const std::vector<std::string> MemTypeNames = [] {
    std::vector<std::string> Names;
    for (StringRef Op : {"load", "store"})
      for (StringRef Elem : ElemClassNames)
        for (StringRef Shape : {"scalar", "vector"})
          Names.push_back((Op + "_" + Elem + "_" + Shape).str());
    return Names;
  }();
  unsigned NameIdx = 0;
  for (unsigned IsLoad : {1, 0})
    for (unsigned C = 0; C != ElemClassNames.size(); ++C)
      for (unsigned IsVec : {0, 1})
        Add(MemTypeNames[NameIdx++], MemByType[IsLoad][C][IsVec]);

  // --- -O3 LoopUnrollPass decision ---
  Add("o3_unroll_eligible", D.Eligible);
  Add("o3_unroll_count", D.Count);
  Add("o3_full_unroll", D.Full);
  Add("o3_runtime_unroll", D.Runtime);
  Add("o3_peel_count", D.PeelCount);
  Add("o3_rolled_size", D.RolledSize);
  Add("o3_unrolled_size", D.UnrolledSize);

  // --- cost of unrolling by k ---
  // Names outlive this function: FeatureRow holds StringRefs.
  static const std::array<std::string, CandidateFactors.size()> FitsNames =
      [] {
        std::array<std::string, CandidateFactors.size()> Names;
        for (auto [I, K] : enumerate(CandidateFactors))
          Names[I] = "fits_partial_x" + std::to_string(K);
        return Names;
      }();
  static const std::array<std::string, CandidateFactors.size()> RemNames =
      [] {
        std::array<std::string, CandidateFactors.size()> Names;
        for (auto [I, K] : enumerate(CandidateFactors))
          Names[I] = "remainder_frac_x" + std::to_string(K);
        return Names;
      }();
  Add("loop_control_cost", ControlCost);
  Add("loop_control_frac", TTIThroughput > 0 ? ControlCost / TTIThroughput : 0);
  for (auto [I, K] : enumerate(CandidateFactors))
    Add(FitsNames[I], D.FitsPartial[I]);
  for (auto [I, K] : enumerate(CandidateFactors))
    Add(RemNames[I],
        TripCount ? static_cast<double>(TripCount % K) / TripCount : 0);

  // --- SCEV ---
  Add("min_stride_bytes", Strides.MinBytes);
  Add("max_stride_bytes", Strides.MaxBytes);
  Add("num_symbolic_stride_accesses", Strides.NumSymbolic);
  Add("tc_expr_size", BECComputable ? BEC->getExpressionSize() : 0);
  Add("tc_depends_on_args", BECComputable && scevDependsOn<Argument>(BEC));
  Add("tc_depends_on_loads", BECComputable && scevDependsOn<LoadInst>(BEC));
  // Exact or profile-estimated trip count only: the max trip count of an
  // `int n` loop is ~2^31 and would make every footprint huge.
  double FootprintTripCount =
      TripCount ? TripCount : getLoopEstimatedTripCount(&L).value_or(0);
  Add("footprint_bytes_est", FootprintTripCount * Strides.NonInvariantBytes);

  // --- loop-access analysis ---
  if (UA.LAIs) {
    const LoopAccessInfo &LAI = UA.LAIs->getInfo(L);
    const MemoryDepChecker &Deps = LAI.getDepChecker();
    double Backward = 0;
    if (const auto *DepList = Deps.getDependences())
      Backward = count_if(*DepList, [](const MemoryDepChecker::Dependence &Dep) {
        return Dep.isPossiblyBackward();
      });
    Add("lai_can_vectorize_memory", LAI.canVectorizeMemory());
    Add("lai_num_runtime_checks", LAI.getNumRuntimePointerChecks());
    Add("lai_dep_distance_bounded", !Deps.isSafeForAnyVectorWidth());
    Add("lai_max_safe_dep_bits", Deps.isSafeForAnyVectorWidth()
                                     ? 0
                                     : Deps.getMaxSafeVectorWidthInBits());
    Add("lai_num_backward_deps", Backward);
  }

  return R;
}
} // namespace llvm
