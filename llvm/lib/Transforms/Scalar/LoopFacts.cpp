//===- LoopFacts.cpp - Per-variable facts of one source loop -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopFacts.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DebugProgramInstruction.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"

#include <cmath>

using namespace llvm;
using namespace llvm::hedatu;

namespace {

/// What the debug records of one local variable say.
struct LocalRecords {
  const DILocalVariable *Var = nullptr;
  /// Allocas the variable's dbg.declare / dbg.assign records point at.
  SmallPtrSet<const Value *, 2> Allocas;
  /// Values it holds inside the loop body.
  SmallVector<const Value *, 4> InLoopValues;
  /// Values it holds outside the loop body.
  SmallVector<const Value *, 4> OutsideValues;
  bool AssignedInLoop = false;
};

} // namespace

// The constant a value is known to be at the loop: a literal, or an integer
// ScalarEvolution folds to a constant. Null otherwise.
static const Constant *constantOf(const Value *V, ScalarEvolution &SE) {
  if (const auto *C = dyn_cast<Constant>(V))
    return isa<ConstantInt, ConstantFP>(C) ? C : nullptr;
  if (!SE.isSCEVable(V->getType()))
    return nullptr;
  const SCEV *S = SE.getSCEV(const_cast<Value *>(V));
  if (const auto *SC = dyn_cast<SCEVConstant>(S))
    return SC->getValue();
  return nullptr;
}

// A constant as a JSON number; empty for a non-finite float.
static std::string printConstant(const Constant *C) {
  std::string Text;
  raw_string_ostream OS(Text);
  if (const auto *CI = dyn_cast<ConstantInt>(C)) {
    if (CI->getBitWidth() == 1)
      OS << (CI->isOne() ? 1 : 0);
    else if (CI->getBitWidth() <= 64)
      OS << CI->getSExtValue();
    else
      return {};
  } else if (const auto *CF = dyn_cast<ConstantFP>(C)) {
    double D = CF->getValueAPF().convertToDouble();
    if (!std::isfinite(D))
      return {};
    OS << format("%.17g", D);
  }
  return OS.str();
}

// Whether V is used, other than by debug records, outside InLoop. Phis
// outside the loop (LCSSA phis, merges after a vectorized loop) count only
// when something uses them in turn.
static bool usedOutside(const Value *V,
                        const SmallPtrSetImpl<const BasicBlock *> &InLoop) {
  SmallVector<const Value *, 8> Worklist{V};
  SmallPtrSet<const Value *, 16> Seen{V};
  while (!Worklist.empty()) {
    const Value *Cur = Worklist.pop_back_val();
    for (const User *U : Cur->users()) {
      const auto *UI = dyn_cast<Instruction>(U);
      if (!UI || InLoop.contains(UI->getParent()))
        continue;
      if (!isa<PHINode>(UI))
        return true;
      if (Seen.insert(UI).second)
        Worklist.push_back(UI);
    }
  }
  return false;
}

// The pointer an instruction writes through, for a store-like instruction.
static const Value *writtenPointer(const Instruction &I) {
  if (const auto *SI = dyn_cast<StoreInst>(&I))
    return SI->getPointerOperand();
  if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I))
    return RMW->getPointerOperand();
  if (const auto *CX = dyn_cast<AtomicCmpXchgInst>(&I))
    return CX->getPointerOperand();
  if (const auto *MI = dyn_cast<AnyMemIntrinsic>(&I))
    return MI->getRawDest();
  return nullptr;
}

// The pointer an instruction reads through, for a load-like instruction.
static const Value *readPointer(const Instruction &I) {
  if (const auto *LI = dyn_cast<LoadInst>(&I))
    return LI->getPointerOperand();
  if (const auto *MT = dyn_cast<AnyMemTransferInst>(&I))
    return MT->getRawSource();
  return nullptr;
}

std::vector<VariableFacts>
llvm::hedatu::computeLoopFacts(ArrayRef<Loop *> Fragments,
                               ScalarEvolution &SE) {
  if (Fragments.empty())
    return {};
  const DILocation *Start = nullptr;
  for (const Loop *L : Fragments)
    if (DebugLoc DL = L->getStartLoc(); DL && !Start)
      Start = DL.get();
  if (!Start)
    return {};
  const DILocation *LoopInlinedAt = Start->getInlinedAt();
  const DISubprogram *Origin = Start->getScope()->getSubprogram();
  Function &F = *Fragments.front()->getHeader()->getParent();

  SmallPtrSet<const BasicBlock *, 32> InLoop;
  for (const Loop *L : Fragments)
    InLoop.insert(L->block_begin(), L->block_end());

  // Locals and parameters of the loop's own function instance.
  MapVector<const DILocalVariable *, LocalRecords> Locals;
  for (const BasicBlock &BB : F) {
    const bool BlockInLoop = InLoop.contains(&BB);
    for (const Instruction &I : BB) {
      for (const DbgVariableRecord &DVR :
           filterDbgVars(I.getDbgRecordRange())) {
        const DILocalVariable *Var = DVR.getVariable();
        if (!Var || Var->getScope()->getSubprogram() != Origin ||
            !DVR.getDebugLoc() ||
            DVR.getDebugLoc()->getInlinedAt() != LoopInlinedAt)
          continue;
        LocalRecords &R = Locals[Var];
        R.Var = Var;
        if (DVR.isDbgDeclare() || DVR.isDbgAssign()) {
          const Value *Address =
              DVR.isDbgAssign() ? DVR.getAddress() : DVR.getValue();
          if (Address && isa<AllocaInst>(Address->stripPointerCasts()))
            R.Allocas.insert(Address->stripPointerCasts());
          if (DVR.isDbgDeclare())
            continue;
        }
        if (DVR.isKillLocation() || DVR.getNumVariableLocationOps() != 1 ||
            DVR.getExpression()->startsWithDeref())
          continue;
        const Value *V = DVR.getValue(0);
        if (BlockInLoop) {
          R.AssignedInLoop = true;
          R.InLoopValues.push_back(V);
        } else {
          R.OutsideValues.push_back(V);
        }
      }
    }
  }

  // Which variable a memory object belongs to: its alloca, or a pointer
  // variable holding it (a parameter `int *a`, a local `p = malloc(..)`).
  auto LocalOwning = [&](const Value *Object) -> LocalRecords * {
    for (auto &KV : Locals) {
      if (KV.second.Allocas.contains(Object) ||
          is_contained(KV.second.OutsideValues, Object) ||
          is_contained(KV.second.InLoopValues, Object))
        return &KV.second;
    }
    return nullptr;
  };

  SmallPtrSet<const DILocalVariable *, 8> LocalWritten;
  MapVector<const GlobalVariable *, VariableFacts> Globals;
  auto GlobalFacts = [&](const GlobalVariable *GV) -> VariableFacts * {
    SmallVector<DIGlobalVariableExpression *, 1> Expressions;
    GV->getDebugInfo(Expressions);
    if (Expressions.empty())
      return nullptr;
    auto [It, Inserted] = Globals.try_emplace(GV);
    if (Inserted) {
      const DIGlobalVariable *DGV = Expressions.front()->getVariable();
      It->second.Name = DGV->getName().str();
      It->second.Kind = isa<DISubprogram, DILexicalBlockBase>(DGV->getScope())
                            ? "static"
                            : "global";
      It->second.Line = DGV->getLine();
      It->second.ConstantMemory = GV->isConstant();
      It->second.InMemory = true;
    }
    return &It->second;
  };

  for (const Loop *L : Fragments) {
    for (const BasicBlock *BB : L->blocks()) {
      for (const Instruction &I : *BB) {
        if (const Value *P = writtenPointer(I)) {
          const Value *Object = getUnderlyingObject(P);
          if (const auto *GV = dyn_cast<GlobalVariable>(Object)) {
            if (VariableFacts *G = GlobalFacts(GV))
              G->Written = true;
          } else if (LocalRecords *R = LocalOwning(Object)) {
            LocalWritten.insert(R->Var);
          }
        }
        if (const Value *P = readPointer(I))
          if (const auto *GV = dyn_cast<GlobalVariable>(getUnderlyingObject(P)))
            GlobalFacts(GV);
      }
    }
  }

  std::vector<VariableFacts> Result;
  for (const auto &[Var, R] : Locals) {
    VariableFacts Facts;
    Facts.Name = Var->getName().str();
    Facts.Kind = Var->getArg() ? "param" : "local";
    Facts.Line = Var->getLine();
    Facts.InMemory = !R.Allocas.empty();
    Facts.Written = LocalWritten.contains(Var);
    Facts.Assigned = R.AssignedInLoop;
    if (!Facts.InMemory && !R.AssignedInLoop && !R.OutsideValues.empty()) {
      const Constant *First = constantOf(R.OutsideValues.front(), SE);
      bool Same = First != nullptr;
      for (const Value *V : R.OutsideValues)
        Same = Same && constantOf(V, SE) == First;
      if (Same)
        Facts.Constant = printConstant(First);
    }
    if (R.AssignedInLoop) {
      bool Out = false;
      for (const Value *V : R.InLoopValues)
        if (const auto *VI = dyn_cast<Instruction>(V);
            VI && InLoop.contains(VI->getParent()))
          Out = Out || usedOutside(VI, InLoop);
      Facts.LiveOut = Out;
    }
    Result.push_back(std::move(Facts));
  }
  for (auto &KV : Globals)
    Result.push_back(std::move(KV.second));
  return Result;
}
