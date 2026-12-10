//===- LoopPointerRangesPrinter.h ------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_LOOPPOINTERRANGESPRINTER_H
#define LLVM_TRANSFORMS_SCALAR_LOOPPOINTERRANGESPRINTER_H

#include "llvm/IR/PassManager.h"
#include "llvm/Support/CommandLine.h"
#include <string>

namespace llvm {

class Function;

/// Command-line knob (`-emit-loop-pointer-ranges=<dir>`) driving
/// LoopPointerRangesPrinterPass when it is inserted into the default
/// pipeline (see PassBuilder::addVectorPasses). Empty = disabled. Declared
/// here so the pipeline builder can consult it without a second, redundant
/// option.
extern cl::opt<std::string> EmitLoopPointerRangesDir;

/// For every innermost loop of each function, uses ScalarEvolution to
/// compute the byte-address range each memory-access base pointer is
/// touched over across all iterations (`llvm::getStartAndEndForAccess`,
/// the same helper LoopAccessAnalysis uses for its runtime checks), and
/// appends one JSON object per loop to `<dir>/manifest.jsonl`:
///
///   {"source_filename":..., "function":..., "loop_line":L, "loop_col":C,
///    "loop_header":..., "backedge_taken_count":"<scev>",
///    "trip_count_is_constant":bool, "trip_count":<int|null>,
///    "pointers":[
///      {"base":"a", "base_kind":"argument"|"alloca"|"global"|"call"|"other",
///       "arg_index":<int|null>, "elem_size":<bytes>,
///       "is_read":bool, "is_write":bool,
///       "low_off_bytes":"<scev>",           // Start - base
///       "span_bytes":"<scev>",              // End - Start  (bytes touched)
///       "span_is_constant":bool, "span_bytes_const":<int|null>,
///       "count_elems":"<scev>",             // span_bytes / elem_size
///       "count_is_constant":bool, "count_const":<int|null>}, ...]}
///
/// A pointer whose range ScalarEvolution can't compute (opaque, non-affine,
/// non-computable trip count) is emitted with "span_bytes":"unknown". This
/// is a read-only analysis; it prints and preserves everything.
///
/// `<dir>` comes from the constructor argument, else from
/// `-emit-loop-pointer-ranges=<dir>`. The directory is created if missing
/// and appended to, so callers wanting a clean manifest should hand each
/// compiler invocation its own fresh directory. Runs at the LoopUnrollPass
/// slot (like LoopSamplePrinterPass) so the ranges match the loop the
/// unroller/checkpointer sees; needs `-g` / `-gline-tables-only` for the
/// source line.
class LoopPointerRangesPrinterPass
    : public PassInfoMixin<LoopPointerRangesPrinterPass> {
  std::string OutputDir;

public:
  explicit LoopPointerRangesPrinterPass(std::string OutputDir = {})
      : OutputDir(std::move(OutputDir)) {}

  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);

  static bool isRequired() { return true; }
};

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_LOOPPOINTERRANGESPRINTER_H
