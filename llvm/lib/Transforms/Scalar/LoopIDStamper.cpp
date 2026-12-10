//===- LoopIDStamper.cpp - Optimization-stable loop identity -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Appends a distinct
// `!{!"hedatu.loop.id", !"<file>:<line>:<col>", !"<origin function>", i64 N}`
// tuple to every loop's `!llvm.loop` node, run before the inliner so the
// location and origin function are pre-inline. See LoopIDStamper.h and
// MLLoopUnrollPass. Also defines the hedatu.loop.role/vf/vf.scalable/ic
// helpers LoopVectorize uses to record each loop's vectorization role.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopIDStamper.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DebugLoc.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Metadata.h"
#include "llvm/Support/Path.h"

using namespace llvm;

#define DEBUG_TYPE "stamp-loop-ids"

cl::opt<bool> llvm::StampLoopIDs(
    "stamp-loop-ids", cl::init(false), cl::Hidden,
    cl::desc("Stamp every loop with an optimization-stable "
             "!\"hedatu.loop.id\" tuple (<file>:<line>:<col>) early in the "
             "pipeline -- before inlining and loop transforms -- for "
             "building loop-unroll training data. See LoopIDStamperPass."));

// The <file>:<line>:<col> identity string for L, from its header/preheader
// DebugLoc as it stands now (the pass runs before anything perturbs it).
// <file> is made absolute (joined with the DILocation's directory) when
// the debug info gives a relative path, so two files of the same name in
// different directories don't collide onto the same key. Falls back to
// "<unknown>:0:0" when the loop has no usable debug location: still
// stamped, so the loop is visible downstream as "had no source loc"
// rather than silently absent.
static std::string computeLoopKey(const Loop &L) {
  if (DebugLoc DL = L.getStartLoc()) {
    if (DILocation *DIL = DL.get()) {
      StringRef File = DIL->getFilename();
      if (!File.empty() && DIL->getLine() != 0) {
        SmallString<128> Path;
        if (llvm::sys::path::is_relative(File))
          Path = DIL->getDirectory();
        llvm::sys::path::append(Path, File);
        return (Twine(Path) + ":" + Twine(DIL->getLine()) + ":" +
                Twine(DIL->getColumn()))
            .str();
      }
    }
  }
  return "<unknown>:0:0";
}

// Finds the tuple keyed on Key among L's !llvm.loop operands, if any. Every
// hedatu.loop.* tuple (id, role, vf, vf.scalable, ic) is a flat MDNode whose
// operand 0 is an MDString key, so this one lookup serves all of them.
static MDNode *findHedatuTuple(const Loop &L, StringRef Key) {
  MDNode *LoopID = L.getLoopID();
  if (!LoopID)
    return nullptr;
  for (const MDOperand &Op : drop_begin(LoopID->operands())) {
    auto *Node = dyn_cast<MDNode>(Op);
    if (!Node || Node->getNumOperands() == 0)
      continue;
    auto *K = dyn_cast<MDString>(Node->getOperand(0));
    if (K && K->getString() == Key)
      return Node;
  }
  return nullptr;
}

// Reads an unsigned-valued single-operand tuple (hedatu.loop.vf/ic).
static std::optional<unsigned> getHedatuLoopUnsigned(const Loop &L,
                                                      StringRef Key) {
  if (MDNode *Tuple = findHedatuTuple(L, Key))
    if (Tuple->getNumOperands() == 2)
      if (auto *Val = dyn_cast<ConstantAsMetadata>(Tuple->getOperand(1)))
        return Val->getValue()->getUniqueInteger().getZExtValue();
  return std::nullopt;
}

StringRef llvm::getHedatuLoopID(const Loop &L) {
  if (MDNode *Tuple = findHedatuTuple(L, HedatuLoopIDKey))
    if (Tuple->getNumOperands() == 4)
      if (auto *Val = dyn_cast<MDString>(Tuple->getOperand(1)))
        return Val->getString();
  return StringRef();
}

StringRef llvm::getHedatuLoopOrigin(const Loop &L) {
  if (MDNode *Tuple = findHedatuTuple(L, HedatuLoopIDKey))
    if (Tuple->getNumOperands() == 4)
      if (auto *Val = dyn_cast<MDString>(Tuple->getOperand(2)))
        return Val->getString();
  return StringRef();
}

StringRef llvm::getHedatuLoopRole(const Loop &L) {
  if (MDNode *Tuple = findHedatuTuple(L, HedatuLoopRoleKey))
    if (Tuple->getNumOperands() == 2)
      if (auto *Val = dyn_cast<MDString>(Tuple->getOperand(1)))
        return Val->getString();
  return StringRef();
}

std::optional<unsigned> llvm::getHedatuLoopVF(const Loop &L) {
  return getHedatuLoopUnsigned(L, HedatuLoopVFKey);
}

std::optional<unsigned> llvm::getHedatuLoopIC(const Loop &L) {
  return getHedatuLoopUnsigned(L, HedatuLoopICKey);
}

// True for the keys setHedatuLoopRole owns, i.e. that it must replace
// in-place rather than duplicate when re-stamping a loop.
static bool isHedatuRoleKey(StringRef Key) {
  return Key == HedatuLoopRoleKey || Key == HedatuLoopVFKey ||
         Key == HedatuLoopVFScalableKey || Key == HedatuLoopICKey;
}

void llvm::setHedatuLoopRole(Loop &L, StringRef Role,
                             std::optional<unsigned> VF, bool VFScalable,
                             std::optional<unsigned> IC) {
  LLVMContext &Ctx = L.getHeader()->getContext();

  SmallVector<Metadata *, 8> MDs(1); // slot 0: self-reference
  if (MDNode *LoopID = L.getLoopID())
    for (const MDOperand &Op : drop_begin(LoopID->operands())) {
      auto *Node = dyn_cast<MDNode>(Op);
      if (Node && Node->getNumOperands() != 0) {
        auto *Key = dyn_cast<MDString>(Node->getOperand(0));
        if (Key && isHedatuRoleKey(Key->getString()))
          continue; // dropped: replaced below
      }
      MDs.push_back(Op.get());
    }

  MDs.push_back(MDNode::get(
      Ctx, {MDString::get(Ctx, HedatuLoopRoleKey), MDString::get(Ctx, Role)}));
  if (VF) {
    MDs.push_back(MDNode::get(
        Ctx, {MDString::get(Ctx, HedatuLoopVFKey),
              ConstantAsMetadata::get(
                  ConstantInt::get(Type::getInt32Ty(Ctx), *VF))}));
    MDs.push_back(MDNode::get(
        Ctx, {MDString::get(Ctx, HedatuLoopVFScalableKey),
              ConstantAsMetadata::get(
                  ConstantInt::get(Type::getInt1Ty(Ctx), VFScalable))}));
  }
  if (IC) {
    MDs.push_back(MDNode::get(
        Ctx, {MDString::get(Ctx, HedatuLoopICKey),
              ConstantAsMetadata::get(
                  ConstantInt::get(Type::getInt32Ty(Ctx), *IC))}));
  }

  MDNode *NewLoopID = MDNode::getDistinct(Ctx, MDs);
  NewLoopID->replaceOperandWith(0, NewLoopID);
  L.setLoopID(NewLoopID);
}

// Append the hedatu.loop.id tuple to L's !llvm.loop node, keeping every
// existing operand and the operand-0 self-reference intact. No-op if L
// already carries the tuple. Mirrors llvm::addStringMetadataToLoop, but
// the tuple itself is a distinct node (loop IDs must be distinct).
static void stampLoop(Loop &L, StringRef OriginFunction, uint64_t Serial) {
  if (!getHedatuLoopID(L).empty())
    return;

  LLVMContext &Ctx = L.getHeader()->getContext();
  Metadata *TupleOps[] = {
      MDString::get(Ctx, HedatuLoopIDKey),
      MDString::get(Ctx, computeLoopKey(L)),
      MDString::get(Ctx, OriginFunction),
      ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(Ctx), Serial))};
  MDNode *Tuple = MDNode::get(Ctx, TupleOps);

  SmallVector<Metadata *, 4> MDs(1); // slot 0 filled with the self-reference
  if (MDNode *LoopID = L.getLoopID())
    for (const MDOperand &Op : drop_begin(LoopID->operands()))
      MDs.push_back(Op.get());
  MDs.push_back(Tuple);

  MDNode *NewLoopID = MDNode::getDistinct(Ctx, MDs);
  NewLoopID->replaceOperandWith(0, NewLoopID);
  L.setLoopID(NewLoopID);
}

PreservedAnalyses LoopIDStamperPass::run(Function &F,
                                         FunctionAnalysisManager &AM) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  auto &LI = AM.getResult<LoopAnalysis>(F);
  uint64_t Serial = 0;
  for (Loop *L : LI.getLoopsInPreorder())
    stampLoop(*L, F.getName(), Serial++);

  // Metadata-only: the CFG and every analysis are untouched.
  return PreservedAnalyses::all();
}
