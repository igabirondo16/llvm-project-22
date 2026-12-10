//===- LoopFeaturePrinter.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Computes a loop's static-feature vector, for building loop-unroll
// training data. See computeFeatures, LoopSampleBuilder.h and
// MLLoopUnrollPass.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_LOOPFEATUREPRINTER_H
#define LLVM_TRANSFORMS_SCALAR_LOOPFEATUREPRINTER_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Compiler.h"
#include <utility>

namespace llvm {

class AssumptionCache;
class BlockFrequencyInfo;
class DominatorTree;
class Loop;
class LoopAccessInfoManager;
class LoopInfo;
class OptimizationRemarkEmitter;
class ProfileSummaryInfo;
class ScalarEvolution;
class TargetTransformInfo;

/// Ordered (name, value) list -- see computeFeatures. Emitted verbatim as a
/// manifest row's "features" object, so this order IS the schema order a
/// downstream consumer (hedatu's dl/features.py:static_feature_vector, or a
/// live ONNX-driven pass such as MLLoopUnrollPass) must agree on.
using FeatureRow = SmallVector<std::pair<StringRef, double>, 64>;

/// Computes \p L's static feature vector, from \p L, \p SE and \p TTI alone
/// -- no other analyses needed. Shared by LoopSamplePrinterPass (the
/// training-data dump, via LoopSampleBuilder.h) and MLLoopUnrollPass (live
/// inference), so the two can never drift apart. ~70 numeric fields:
///
///   - the 18 features of mLOOP (Zheng et al., NAS'24, Table I):
///     num_instr, num_float_ops, num_phis, num_branches, num_calls,
///     num_operands, num_preds, num_memory_ops, num_succ,
///     num_unique_predicates, ends_with_unreachable, trip_count,
///     ends_with_return, num_uses, ends_with_cond_branch,
///     num_blocks_in_lp, ends_with_branch, loop_depth;
///   - loop-shape extras: num_exiting_blocks, num_exit_blocks,
///     num_latches, num_header_phis, is_rotated_form,
///     is_loop_simplify_form, has_dedicated_exits;
///   - trip-count / SCEV extras: trip_count_known, trip_count_max,
///     trip_multiple, backedge_computable, estimated_trip_count,
///     parent_trip_count;
///   - instruction-mix extras: num_loads, num_stores, num_gep,
///     num_int_arith_ops, num_div_rem_ops, num_cast_ops, num_select,
///     num_cmp_ops, num_vector_ops, num_intrinsic_calls,
///     num_indirect_calls, num_volatile_mem_ops, num_atomic_ops,
///     num_masked_mem_ops;
///   - data-flow / pressure extras: num_live_in_insts, num_live_in_args,
///     num_live_out_values, num_distinct_mem_bases, max_result_uses;
///   - context extras: num_sibling_loops, in_optsize_function,
///     has_unroll_enable, has_unroll_disable, explicit_unroll_count,
///     has_vectorize_enable, is_already_vectorized;
///   - arithmetic intensity: fp_ops, int_ops, bytes_loaded, bytes_stored,
///     num_invariant_accesses, num_unit_stride_accesses,
///     num_strided_accesses, num_irregular_accesses, bytes_streamed --
///     raw numerators/denominators only, no ratios (0-byte denominators are
///     possible; leave the division to downstream Python);
///   - loop-carried dependences (over the header phis): num_reduction_phis,
///     num_fp_reductions, num_induction_phis, num_other_recurrences;
///   - target cost: tti_throughput_cost, tti_size_cost,
///     num_invalid_tti_costs.
LLVM_ABI FeatureRow computeFeatures(Loop &L, ScalarEvolution &SE,
                                    const TargetTransformInfo &TTI);

/// The analyses computeUnrollFeatures needs on top of computeFeatures's --
/// the same ones LoopUnrollPass hands its own cost model.
struct UnrollFeatureAnalyses {
  LoopInfo &LI;
  DominatorTree &DT;
  AssumptionCache &AC;
  OptimizationRemarkEmitter &ORE;
  BlockFrequencyInfo &BFI;
  ProfileSummaryInfo *PSI = nullptr;
  /// For the lai_* features; they are left out when null.
  LoopAccessInfoManager *LAIs = nullptr;
};

/// Computes \p L's unroll-context features: what IR2Vec and computeFeatures
/// miss about how the loop will actually be unrolled. Emitted as a separate
/// "unroll_features" object, so computeFeatures's schema never changes:
///
///   - vectorization: vf, ic (the hedatu.loop.vf / hedatu.loop.ic stamps
///     LoopVectorize leaves under -stamp-loop-ids; 1 for an unvectorized or
///     scalar-remainder loop). One iteration of \p L runs vf * ic source
///     iterations;
///   - per-iteration resource use, each instruction weighted by its block's
///     frequency relative to the header (so a rarely-taken branch counts
///     less): instrs_per_iter, loads_per_iter, stores_per_iter,
///     bytes_loaded_per_iter, bytes_stored_per_iter, fp_ops_per_iter,
///     int_ops_per_iter (both lane-weighted, as fp_ops / int_ops),
///     branches_per_iter, tti_throughput_per_iter;
///   - memory accesses by element type, per iteration and block-frequency
///     weighted like the above (IR2Vec reduces every store to VoidTy and
///     every GEP to PointerTy, so it never sees these):
///     <load|store>_<i8|i16|i32|i64|f32|f64|ptr|other>_<scalar|vector>;
///   - what -O3's own LoopUnrollPass would do to \p L: o3_unroll_eligible,
///     o3_unroll_count (1 = not unrolled), o3_full_unroll,
///     o3_runtime_unroll, o3_peel_count, o3_rolled_size and
///     o3_unrolled_size (UnrollCostEstimator's estimates). Computed with
///     tryToUnrollLoop's own setup at OptLevel 3, but ignoring
///     llvm.loop.unroll.disable: the training compile adds it via
///     -fno-unroll-loops, the -O3 reference compile does not;
///   - cost of unrolling by k, for k in 2..64. UnrollCostEstimator's size
///     at k is linear in o3_rolled_size, so only what is not is emitted:
///     loop_control_cost / loop_control_frac (TTI throughput cost of the
///     latch branch, its compare and the induction increments -- what
///     unrolling by k runs once instead of k times), fits_partial_x<k>
///     (unrolled size below -O3's partial-unroll threshold) and
///     remainder_frac_x<k> (trip count mod k over trip count; 0 without an
///     exact constant trip count);
///   - SCEV: min_stride_bytes / max_stride_bytes (over accesses with a
///     constant, non-zero step; 0 if none), num_symbolic_stride_accesses
///     (step not a constant), tc_expr_size (backedge-taken count SCEV size;
///     0 if not computable), tc_depends_on_args / tc_depends_on_loads,
///     footprint_bytes_est (exact or profile-estimated trip count x bytes
///     of the non-invariant accesses per iteration; 0 without either);
///   - loop-access analysis (only with UnrollFeatureAnalyses::LAIs):
///     lai_can_vectorize_memory, lai_num_runtime_checks,
///     lai_dep_distance_bounded / lai_max_safe_dep_bits (0 if unbounded),
///     lai_num_backward_deps.
LLVM_ABI FeatureRow computeUnrollFeatures(Loop &L, ScalarEvolution &SE,
                                          const TargetTransformInfo &TTI,
                                          const UnrollFeatureAnalyses &UA);

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_LOOPFEATUREPRINTER_H
