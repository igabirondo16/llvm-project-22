//===- LoopPointerRangesPrinter.cpp - Per-loop pointer footprint dumper --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// For every innermost loop, uses ScalarEvolution + the LoopAccessAnalysis
// helper getStartAndEndForAccess() to compute the [Start, End) byte range
// each base pointer is touched over across all iterations, and dumps it as
// JSON. Intended for the hedatu checkpointer: it replaces the source-level
// "how many elements does this pointer point at" heuristics with the
// compiler's own answer. See LoopPointerRangesPrinter.h.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopPointerRangesPrinter.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopAccessAnalysis.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Argument.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugLoc.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <cctype>
#include <optional>
#include <system_error>

using namespace llvm;

#define DEBUG_TYPE "loop-pointer-ranges-printer"

cl::opt<std::string> llvm::EmitLoopPointerRangesDir(
    "emit-loop-pointer-ranges", cl::init(""), cl::Hidden, cl::value_desc("dir"),
    cl::desc("Emit, for every innermost loop, the ScalarEvolution-computed "
             "byte range each base pointer is accessed over (manifest.jsonl), "
             "at the point LoopUnrollPass runs. For the hedatu checkpointer's "
             "pointer sizing; see LoopPointerRangesPrinterPass."));

namespace {

void writeJSONString(raw_ostream &OS, StringRef S) {
  OS << '"';
  for (unsigned char C : S) {
    switch (C) {
    case '"':
      OS << "\\\"";
      break;
    case '\\':
      OS << "\\\\";
      break;
    case '\n':
      OS << "\\n";
      break;
    case '\r':
      OS << "\\r";
      break;
    case '\t':
      OS << "\\t";
      break;
    default:
      if (C < 0x20)
        OS << format("\\u%04x", static_cast<unsigned>(C));
      else
        OS << static_cast<char>(C);
    }
  }
  OS << '"';
}

std::string scevToString(const SCEV *S) {
  std::string Str;
  raw_string_ostream OS(Str);
  OS << *S;
  return OS.str();
}

// If S is a constant that fits in int64, return it.
std::optional<int64_t> constSCEV(const SCEV *S) {
  if (const auto *C = dyn_cast<SCEVConstant>(S)) {
    const APInt &V = C->getAPInt();
    if (V.getSignificantBits() <= 64)
      return V.getSExtValue();
  }
  return std::nullopt;
}

/// Cap on the rendered C expression: a min/max tree over many struct-field
/// accesses expands into an exponentially nested ternary. Anything past a
/// few hundred bytes is not a usable alloc_count_expr -- give up on it.
static constexpr size_t kMaxCExprLen = 600;

/// Render `S` as a C expression in terms of the enclosing function's
/// PARAMETER names (and global names), or return false if it references
/// anything a caller can't name at the loop site -- a load, a call, a phi,
/// a leftover AddRec -- or the expression grows past kMaxCExprLen.
/// Sign/zero-extend and truncate are transparent (all values here are
/// non-negative sizes). The result is spliceable straight into the
/// checkpoint probe right before the loop, exactly like LoopCheckpointer's
/// other alloc_count_expr strings.
bool scevToC(const SCEV *S, std::string &Out) {
  if (Out.size() > kMaxCExprLen)
    return false;
  if (const auto *C = dyn_cast<SCEVConstant>(S)) {
    SmallString<32> B;
    C->getAPInt().toStringSigned(B);
    Out += "(";
    Out += B;
    Out += ")";
    return true;
  }
  if (const auto *U = dyn_cast<SCEVUnknown>(S)) {
    const Value *V = U->getValue();
    if (!V->hasName())
      return false;
    if (!isa<Argument>(V) && !isa<GlobalVariable>(V))
      return false; // a load / call / phi / sizeof -- not nameable in C
    Out += "(";
    Out += V->getName();
    Out += ")";
    return true;
  }
  auto Nary = [&](const SCEVNAryExpr *E, const char *Op) -> bool {
    Out += "(";
    for (unsigned I = 0, N = E->getNumOperands(); I != N; ++I) {
      if (I)
        Out += Op;
      if (!scevToC(E->getOperand(I), Out))
        return false;
    }
    Out += ")";
    return true;
  };
  auto MinMax = [&](const SCEVMinMaxExpr *E, const char *Cmp) -> bool {
    // fold pairwise: (a CMP b ? a : b), nested for >2 operands
    std::string Acc;
    if (!scevToC(E->getOperand(0), Acc))
      return false;
    for (unsigned I = 1, N = E->getNumOperands(); I != N; ++I) {
      if (Acc.size() > kMaxCExprLen)
        return false;
      std::string B;
      if (!scevToC(E->getOperand(I), B))
        return false;
      Acc = "((" + Acc + ")" + Cmp + "(" + B + ")?(" + Acc + "):(" + B + "))";
    }
    Out += Acc;
    return true;
  };
  if (const auto *E = dyn_cast<SCEVAddExpr>(S))
    return Nary(E, "+");
  if (const auto *E = dyn_cast<SCEVMulExpr>(S))
    return Nary(E, "*");
  if (const auto *E = dyn_cast<SCEVUDivExpr>(S)) {
    Out += "(";
    if (!scevToC(E->getLHS(), Out))
      return false;
    Out += "/";
    if (!scevToC(E->getRHS(), Out))
      return false;
    Out += ")";
    return true;
  }
  if (const auto *E = dyn_cast<SCEVSMaxExpr>(S))
    return MinMax(E, ">");
  if (const auto *E = dyn_cast<SCEVUMaxExpr>(S))
    return MinMax(E, ">");
  if (const auto *E = dyn_cast<SCEVSMinExpr>(S))
    return MinMax(E, "<");
  if (const auto *E = dyn_cast<SCEVUMinExpr>(S))
    return MinMax(E, "<");
  if (const auto *E = dyn_cast<SCEVCastExpr>(S)) // zext / sext / trunc / ptrtoint
    return scevToC(E->getOperand(), Out);
  return false; // AddRec, VScale, SequentialUMin, ...
}

std::optional<std::string> scevCExpr(const SCEV *S) {
  std::string Out;
  if (scevToC(S, Out))
    return Out;
  return std::nullopt;
}

struct PtrRange {
  const Value *Base = nullptr;
  // Byte offsets relative to Base (integer SCEVs), across all accesses.
  const SCEV *LowOff = nullptr;  // min(Start - Base)
  const SCEV *HighOff = nullptr; // max(End   - Base)
  uint64_t MinElemSize = ~0ULL;
  bool IsRead = false;
  bool IsWrite = false;
  bool Unknown = false; // some access to this base could not be bounded
};

const char *baseKind(const Value *V, std::optional<unsigned> &ArgIdx) {
  ArgIdx.reset();
  if (const auto *A = dyn_cast<Argument>(V)) {
    ArgIdx = A->getArgNo();
    return "argument";
  }
  if (isa<AllocaInst>(V))
    return "alloca";
  if (isa<GlobalVariable>(V))
    return "global";
  if (const auto *CB = dyn_cast<CallBase>(V)) {
    (void)CB;
    return "call";
  }
  return "other";
}

} // namespace

PreservedAnalyses
LoopPointerRangesPrinterPass::run(Function &F, FunctionAnalysisManager &AM) {
  std::string Dir = OutputDir.empty() ? EmitLoopPointerRangesDir : OutputDir;
  if (Dir.empty()) {
    F.getContext().emitError("LoopPointerRangesPrinterPass: no output directory "
                             "set (use -emit-loop-pointer-ranges=<dir>)");
    return PreservedAnalyses::all();
  }

  auto &LI = AM.getResult<LoopAnalysis>(F);
  if (LI.empty())
    return PreservedAnalyses::all();
  auto &SE = AM.getResult<ScalarEvolutionAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  auto &AC = AM.getResult<AssumptionAnalysis>(F);
  const DataLayout &DL = F.getParent()->getDataLayout();

  if (std::error_code EC = sys::fs::create_directories(Dir)) {
    F.getContext().emitError("LoopPointerRangesPrinterPass: cannot create '" +
                             Dir + "': " + EC.message());
    return PreservedAnalyses::all();
  }
  SmallString<256> ManifestPath(Dir);
  sys::path::append(ManifestPath, "manifest.jsonl");
  std::error_code MEC;
  raw_fd_ostream Manifest(ManifestPath, MEC,
                          sys::fs::OF_Append | sys::fs::OF_Text);
  if (MEC) {
    F.getContext().emitError("LoopPointerRangesPrinterPass: cannot open '" +
                             ManifestPath + "': " + MEC.message());
    return PreservedAnalyses::all();
  }

  for (Loop *L : LI.getLoopsInPreorder()) {
    if (!L->isInnermost())
      continue;

    const SCEV *BTC = SE.getBackedgeTakenCount(L);
    // Prototype: only the exact backedge-taken count. The symbolic-max
    // path in getStartAndEndForAccess needs loop guards and wrap proofs
    // and is easy to trip; skip it for now (a loop with no exact BTC is
    // reported as "unknown").
    bool ExactBTC = !isa<SCEVCouldNotCompute>(BTC);

    // Per-base aggregation, insertion-ordered for stable output.
    MapVector<const Value *, PtrRange> Ranges;

    std::optional<ScalarEvolution::LoopGuards> LG;
    if (ExactBTC)
      LG.emplace(ScalarEvolution::LoopGuards::collect(L, SE));

    for (BasicBlock *BB : L->blocks()) {
      for (Instruction &I : *BB) {
        Value *Ptr = getLoadStorePointerOperand(&I);
        if (!Ptr)
          continue;
        Type *AccessTy = getLoadStoreType(&I);
        bool IsWrite = isa<StoreInst>(I);

        const SCEV *PtrSCEV = SE.getSCEV(Ptr);
        const SCEV *BaseSCEV = SE.getPointerBase(PtrSCEV);
        const Value *Base = nullptr;
        if (const auto *U = dyn_cast<SCEVUnknown>(BaseSCEV))
          Base = U->getValue();
        if (!Base)
          Base = getUnderlyingObject(Ptr);
        if (!Base)
          continue;

        PtrRange &R = Ranges[Base];
        R.Base = Base;
        (IsWrite ? R.IsWrite : R.IsRead) = true;
        uint64_t ElemSize = DL.getTypeStoreSize(AccessTy).getFixedValue();
        R.MinElemSize = std::min(R.MinElemSize, ElemSize);

        if (!ExactBTC) {
          R.Unknown = true;
          continue;
        }

        DenseMap<std::pair<const SCEV *, Type *>,
                 std::pair<const SCEV *, const SCEV *>>
            Cache;
        auto [ScStart, ScEnd] = getStartAndEndForAccess(
            L, PtrSCEV, AccessTy, BTC, BTC, &SE, &Cache, &DT, &AC, LG);
        if (isa<SCEVCouldNotCompute>(ScStart) ||
            isa<SCEVCouldNotCompute>(ScEnd)) {
          R.Unknown = true;
          continue;
        }

        // getStartAndEndForAccess only folds the innermost loop's AddRec;
        // an access like A[i][j] leaves the enclosing loops' AddRecs in
        // ScStart/ScEnd (they are loop-invariant w.r.t. the innermost
        // loop). Fold those too so the reported range is the FULL nest
        // footprint, not one row. Start at iteration 0, end at BTC.
        bool Folded = true;
        for (unsigned Guard = 0; Guard < 8; ++Guard) {
          const auto *AR = dyn_cast<SCEVAddRecExpr>(ScStart);
          if (!AR)
            break;
          ScStart = AR->getStart();
        }
        for (unsigned Guard = 0; Guard < 8; ++Guard) {
          const auto *AR = dyn_cast<SCEVAddRecExpr>(ScEnd);
          if (!AR)
            break;
          const SCEV *Bk = SE.getBackedgeTakenCount(AR->getLoop());
          if (isa<SCEVCouldNotCompute>(Bk) || !AR->isAffine()) {
            Folded = false;
            break;
          }
          ScEnd = AR->evaluateAtIteration(Bk, SE);
        }
        if (!Folded || isa<SCEVCouldNotCompute>(ScStart) ||
            isa<SCEVCouldNotCompute>(ScEnd) ||
            isa<SCEVAddRecExpr>(ScStart) || isa<SCEVAddRecExpr>(ScEnd)) {
          R.Unknown = true;
          continue;
        }

        // Convert both to *integer byte offsets relative to Base* right
        // away, so the per-base umin/umax below never mixes pointer SCEVs.
        const SCEV *StartOff = SE.getMinusSCEV(ScStart, BaseSCEV);
        const SCEV *EndOff = SE.getMinusSCEV(ScEnd, BaseSCEV);
        if (isa<SCEVCouldNotCompute>(StartOff) ||
            isa<SCEVCouldNotCompute>(EndOff) || StartOff->getType() !=
                                                    EndOff->getType()) {
          R.Unknown = true;
          continue;
        }
        R.LowOff =
            R.LowOff ? SE.getUMinExpr(R.LowOff, StartOff) : StartOff;
        R.HighOff = R.HighOff ? SE.getUMaxExpr(R.HighOff, EndOff) : EndOff;
      }
    }

    if (Ranges.empty())
      continue;

    unsigned Line = 0, Col = 0;
    if (const DebugLoc &DbgLoc = L->getStartLoc()) {
      Line = DbgLoc.getLine();
      Col = DbgLoc.getCol();
    }

    Manifest << "{\"source_filename\":";
    writeJSONString(Manifest, F.getParent()->getSourceFileName());
    Manifest << ",\"function\":";
    writeJSONString(Manifest, F.getName());
    Manifest << ",\"loop_line\":" << Line << ",\"loop_col\":" << Col
             << ",\"loop_header\":";
    writeJSONString(Manifest, L->getHeader()->getName());
    Manifest << ",\"backedge_taken_count\":";
    writeJSONString(Manifest,
                    ExactBTC ? scevToString(BTC) : std::string("unknown"));
    Manifest << ",\"btc_is_exact\":" << (ExactBTC ? "true" : "false");
    if (auto TC = ExactBTC ? constSCEV(BTC) : std::nullopt)
      Manifest << ",\"trip_count\":" << (*TC + 1);
    else
      Manifest << ",\"trip_count\":null";
    Manifest << ",\"pointers\":[";

    bool First = true;
    for (const auto &KV : Ranges) {
      const PtrRange &R = KV.second;
      if (!First)
        Manifest << ',';
      First = false;

      std::optional<unsigned> ArgIdx;
      const char *Kind = baseKind(R.Base, ArgIdx);
      uint64_t ElemSize = R.MinElemSize == ~0ULL ? 0 : R.MinElemSize;

      Manifest << "{\"base\":";
      writeJSONString(Manifest, R.Base->getName());
      Manifest << ",\"base_kind\":";
      writeJSONString(Manifest, Kind);
      Manifest << ",\"arg_index\":";
      if (ArgIdx)
        Manifest << *ArgIdx;
      else
        Manifest << "null";
      Manifest << ",\"elem_size\":" << ElemSize << ",\"is_read\":"
               << (R.IsRead ? "true" : "false")
               << ",\"is_write\":" << (R.IsWrite ? "true" : "false");

      if (R.Unknown || !R.LowOff || !R.HighOff ||
          isa<SCEVCouldNotCompute>(R.LowOff) ||
          isa<SCEVCouldNotCompute>(R.HighOff)) {
        Manifest << ",\"span_bytes\":\"unknown\"}";
        continue;
      }

      const SCEV *Span = SE.getMinusSCEV(R.HighOff, R.LowOff);
      if (isa<SCEVCouldNotCompute>(Span)) {
        Manifest << ",\"span_bytes\":\"unknown\"}";
        continue;
      }
      Manifest << ",\"low_off_bytes\":";
      writeJSONString(Manifest, scevToString(R.LowOff));
      Manifest << ",\"span_bytes\":";
      writeJSONString(Manifest, scevToString(Span));
      auto SpanC = constSCEV(Span);
      Manifest << ",\"span_is_constant\":" << (SpanC ? "true" : "false")
               << ",\"span_bytes_const\":";
      if (SpanC)
        Manifest << *SpanC;
      else
        Manifest << "null";

      if (ElemSize) {
        const SCEV *Count = SE.getUDivExpr(
            Span, SE.getConstant(Span->getType(), ElemSize));
        Manifest << ",\"count_elems\":";
        writeJSONString(Manifest, scevToString(Count));
        auto CountC = constSCEV(Count);
        Manifest << ",\"count_is_constant\":" << (CountC ? "true" : "false")
                 << ",\"count_const\":";
        if (CountC)
          Manifest << *CountC;
        else
          Manifest << "null";
      }

      // C expressions (in terms of the function's parameter / global
      // names) the checkpointer can splice straight in as an
      // alloc_count_expr. Null when the SCEV references something a caller
      // can't name at the loop site (a load, a call, ...).
      auto LowC = scevCExpr(R.LowOff);
      auto SpanCExpr = scevCExpr(Span);
      Manifest << ",\"low_off_c_expr\":";
      if (LowC)
        writeJSONString(Manifest, *LowC);
      else
        Manifest << "null";
      Manifest << ",\"span_bytes_c_expr\":";
      if (SpanCExpr)
        writeJSONString(Manifest, *SpanCExpr);
      else
        Manifest << "null";
      Manifest << "}";
    }
    Manifest << "]}\n";
  }

  Manifest.close();
  return PreservedAnalyses::all();
}
