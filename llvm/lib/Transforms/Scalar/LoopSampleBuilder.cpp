//===- LoopSampleBuilder.cpp - Per-source-loop sample builder ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopSampleBuilder.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DebugLoc.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/WithColor.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Scalar/LoopIDStamper.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/LoopUtils.h"

#include <map>
#include <tuple>

using namespace llvm;
using namespace llvm::hedatu;

// Full-path "<path>:<line>:<col>" for DIL, making a relative filename
// absolute by joining it with DIL's directory -- mirrors LoopIDStamper's
// computeLoopKey (duplicated here since that one has internal linkage), so
// two files of the same name in different directories never collide.
static std::string absolutePath(const DILocation &DIL) {
  StringRef File = DIL.getFilename();
  if (File.empty() || DIL.getLine() == 0)
    return {};
  SmallString<128> Path;
  if (sys::path::is_relative(File))
    Path = DIL.getDirectory();
  sys::path::append(Path, File);
  return (Twine(Path) + ":" + Twine(DIL.getLine()) + ":" + Twine(DIL.getColumn()))
      .str();
}

// Full-path "<path>:<line>:<col>" for L's start location. Empty if L has no
// usable debug location.
static std::string absoluteLoopLocation(const Loop &L) {
  DebugLoc DL = L.getStartLoc();
  return DL ? absolutePath(*DL.get()) : std::string();
}

// Serializes L's start location's inlinedAt chain as
// "file:line:col@file:line:col@...", innermost call site first (the one
// closest to L); empty if L (or its current occurrence) is not itself
// inlined.
static std::string serializeInlinedAt(const Loop &L) {
  DebugLoc DL = L.getStartLoc();
  if (!DL)
    return {};
  std::string Result;
  raw_string_ostream OS(Result);
  bool First = true;
  for (const DILocation *Cur = DL.get()->getInlinedAt(); Cur;
       Cur = Cur->getInlinedAt()) {
    if (!First)
      OS << '@';
    First = false;
    OS << absolutePath(*Cur);
  }
  return OS.str();
}

static LoopKey computeLoopKey(const Loop &L, unsigned &NoLocCounter) {
  LoopKey Key;
  Key.InlinedAt = serializeInlinedAt(L);

  if (StringRef Id = getHedatuLoopID(L); !Id.empty()) {
    Key.HedatuID = Id.str();
    Key.OriginFunction = getHedatuLoopOrigin(L).str();
    Key.Stamped = true;
    return Key;
  }

  if (std::string Loc = absoluteLoopLocation(L); !Loc.empty()) {
    Key.HedatuID = std::move(Loc);
    return Key;
  }

  // No usable location at all: a synthetic, always-unique id so this loop
  // never merges with another.
  Key.HedatuID = ("<unknown>:0:0#" + Twine(++NoLocCounter)).str();
  return Key;
}

// A fragment's GraphRole is its FragmentRole, converted by value.
static_assert(static_cast<unsigned>(GraphRole::MainVector) ==
                  static_cast<unsigned>(FragmentRole::MainVector) &&
              static_cast<unsigned>(GraphRole::EpilogueVector) ==
                  static_cast<unsigned>(FragmentRole::EpilogueVector) &&
              static_cast<unsigned>(GraphRole::Scalar) ==
                  static_cast<unsigned>(FragmentRole::Scalar));

static FragmentRole roleOf(const Loop &L) {
  StringRef Role = getHedatuLoopRole(L);
  if (Role == HedatuLoopRoleMainVector)
    return FragmentRole::MainVector;
  if (Role == HedatuLoopRoleEpilogueVector)
    return FragmentRole::EpilogueVector;
  // "scalar-remainder", or no role stamp at all (never vectorized).
  return FragmentRole::Scalar;
}

static FragmentSample buildFragment(Loop &L, ScalarEvolution &SE,
                                    const ir2vec::Embedder *Emb, unsigned Dim,
                                    const TargetTransformInfo &TTI) {
  FragmentSample FS;
  FS.L = &L;
  FS.Features = computeFeatures(L, SE, TTI);

  ir2vec::Embedding Sum;
  if (Emb)
    Sum = ir2vec::Embedding(Dim, 0.0);
  unsigned NumInstrs = 0;
  for (BasicBlock *BB : L.blocks()) {
    NumInstrs += range_size(BB->instructionsWithoutDebug());
    if (Emb)
      Sum += Emb->getBBVector(*BB);
  }
  FS.NumInstrs = NumInstrs;
  FS.BodySum = std::move(Sum);
  return FS;
}

// Live-ins for one group, over the union of its present fragments: operands
// used inside any fragment whose definition is outside all of them. A single
// Seen set dedupes an operand shared by several instructions (or fragments)
// so it is only counted once.
static void computeLiveIns(LoopSample &LS, const ir2vec::Embedder *Emb,
                           unsigned Dim) {
  SmallPtrSet<const BasicBlock *, 16> UnionBlocks;
  for (const std::optional<FragmentSample> &Frag : LS.Fragments)
    if (Frag)
      for (BasicBlock *BB : Frag->L->blocks())
        UnionBlocks.insert(BB);

  ir2vec::Embedding Sum;
  if (Emb)
    Sum = ir2vec::Embedding(Dim, 0.0);
  SmallPtrSet<const Value *, 32> Seen;
  for (const std::optional<FragmentSample> &Frag : LS.Fragments) {
    if (!Frag)
      continue;
    for (BasicBlock *BB : Frag->L->blocks()) {
      for (const Instruction &I : BB->instructionsWithoutDebug()) {
        for (const Use &Op : I.operands()) {
          Value *V = Op.get();
          if (!Seen.insert(V).second)
            continue;
          if (auto *OpI = dyn_cast<Instruction>(V)) {
            if (UnionBlocks.contains(OpI->getParent()))
              continue; // defined inside the group: not a live-in.
            if (Emb)
              Sum += Emb->getInstVector(*OpI);
            ++LS.NumLiveInInsts;
          } else if (isa<Argument>(V)) {
            ++LS.NumLiveInArgs;
          }
        }
      }
    }
  }
  LS.LiveInSum = std::move(Sum);
}

static LoopGraph buildGraph(const LoopSample &LS, const LoopInfo &LI,
                            const LoopGraphOptions &Options) {
  SmallVector<GraphFragment, NumRoles> Fragments;
  for (unsigned R = 0; R != NumRoles; ++R)
    if (const std::optional<FragmentSample> &Frag = LS.Fragments[R])
      Fragments.push_back({Frag->L, static_cast<GraphRole>(R)});
  return buildLoopGraph(Fragments, LI, Options.DT, Options.WithFullText);
}

// The sample's fragments as perfograph::GraphBuilder's group of one source
// loop: each loop with its LoopInfo preorder index, in program order (header
// position in the function), the order GraphBuilder expects.
static perfograph::Graph
buildPerfograph(const LoopSample &LS, const LoopInfo &LI, ScalarEvolution &SE,
                const perfograph::BuilderOptions &Options) {
  DenseMap<const Loop *, uint32_t> PreorderIndex;
  for (const Loop *L : LI.getLoopsInPreorder())
    PreorderIndex[L] = PreorderIndex.size();

  std::vector<perfograph::LoopRef> Group;
  for (const std::optional<FragmentSample> &Frag : LS.Fragments)
    if (Frag)
      Group.push_back({Frag->L, PreorderIndex.lookup(Frag->L)});

  DenseMap<const BasicBlock *, unsigned> Position;
  for (const BasicBlock &BB : *Group.front().L->getHeader()->getParent())
    Position[&BB] = Position.size();
  llvm::sort(Group, [&](perfograph::LoopRef A, perfograph::LoopRef B) {
    return Position.lookup(A.L->getHeader()) <
           Position.lookup(B.L->getHeader());
  });
  return perfograph::GraphBuilder(Options).build(Group, LI, &SE);
}

// Fills every fragment's UnrollFeatures, last, once every other feature and
// embedding is computed: first puts each fragment loop into the same
// loop-simplify + LCSSA form LoopUnrollPass::run gives it right before
// deciding (its cost analysis asserts on anything else). Only adds
// preheader / dedicated exit blocks and LCSSA phis outside the loop body, so
// it cannot change what was computed before it.
static void addUnrollFeatures(SmallVectorImpl<LoopSample> &Samples,
                              ScalarEvolution &SE,
                              const TargetTransformInfo &TTI,
                              const UnrollFeatureAnalyses &UA) {
  for (LoopSample &LS : Samples) {
    for (std::optional<FragmentSample> &Frag : LS.Fragments) {
      if (!Frag)
        continue;
      simplifyLoop(Frag->L, &UA.DT, &UA.LI, &SE, &UA.AC, nullptr,
                   /*PreserveLCSSA=*/false);
      formLCSSARecursively(*Frag->L, UA.DT, &UA.LI, &SE);
      Frag->UnrollFeatures = computeUnrollFeatures(*Frag->L, SE, TTI, UA);
    }
  }
}

SmallVector<LoopSample, 0>
llvm::hedatu::buildLoopSamples(LoopInfo &LI, ScalarEvolution &SE,
                               const ir2vec::Embedder *Emb, unsigned Dim,
                               const TargetTransformInfo &TTI,
                               const UnrollFeatureAnalyses *UA,
                               const LoopGraphOptions *Graphs,
                               const perfograph::BuilderOptions *Perfographs) {
  using KeyTuple = std::tuple<std::string, std::string, std::string>;
  std::map<KeyTuple, LoopSample> Groups;
  unsigned NoLocCounter = 0;

  for (Loop *L : LI.getLoopsInPreorder()) {
    if (!L->isInnermost())
      continue;

    LoopKey Key = computeLoopKey(*L, NoLocCounter);
    KeyTuple KT{Key.HedatuID, Key.OriginFunction, Key.InlinedAt};
    auto It = Groups.find(KT);
    if (It == Groups.end()) {
      LoopSample LS;
      LS.Key = Key;
      It = Groups.emplace(std::move(KT), std::move(LS)).first;
    }
    LoopSample &LS = It->second;

    FragmentRole R = roleOf(*L);
    std::optional<FragmentSample> &Slot = LS.fragment(R);
    if (Slot) {
      LS.Ambiguous = true;
      WithColor::warning()
          << "LoopSamplePrinterPass: two loops claim the same role for "
             "source loop '"
          << Key.HedatuID << "' in function '"
          << L->getHeader()->getParent()->getName()
          << "' -- keeping the first\n";
      continue;
    }
    Slot = buildFragment(*L, SE, Emb, Dim, TTI);
  }

  SmallVector<LoopSample, 0> Result;
  Result.reserve(Groups.size());
  for (auto &KV : Groups)
    Result.push_back(std::move(KV.second));

  for (LoopSample &LS : Result) {
    computeLiveIns(LS, Emb, Dim);

    assert(any_of(LS.Fragments,
                  [](const std::optional<FragmentSample> &F) {
                    return F.has_value();
                  }) &&
           "LoopSample with no fragments");
    for (const std::optional<FragmentSample> &Frag : LS.Fragments) {
      if (!Frag)
        continue;
      assert(Frag->NumInstrs > 0 && "fragment with no instructions");
      assert((!Emb || Frag->BodySum.size() == Dim) &&
             "BodySum size mismatch");
    }
    assert((!Emb || LS.LiveInSum.size() == Dim) && "LiveInSum size mismatch");
  }

  if (Graphs)
    for (LoopSample &LS : Result)
      LS.Graph = buildGraph(LS, LI, *Graphs);
  if (Perfographs)
    for (LoopSample &LS : Result)
      LS.Perfograph = buildPerfograph(LS, LI, SE, *Perfographs);

  if (UA)
    addUnrollFeatures(Result, SE, TTI, *UA);
  return Result;
}
