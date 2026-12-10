; Tests a few of the new computeFeatures extras (arithmetic intensity,
; loop-carried dependences) added on top of LoopSamplePrinterPass
; (-emit-loop-samples=<dir>). None of these loops are vectorized, so each
; row's "scalar" role holds the loop's own features.

; RUN: rm -rf %t && mkdir -p %t
; RUN: opt -disable-output -passes='emit-loop-samples' -emit-loop-samples=%t %s
; RUN: cat %t/*.jsonl | FileCheck %s

target datalayout = "e-m:e-i64:64-n32:64-v128:128:128"

; ---------------------------------------------------------------------
; Unit-stride float loop: 2 float loads (4 bytes each), 1 float store
; (4 bytes), 1 fadd. All three accesses step by sizeof(float) == 4.
; ---------------------------------------------------------------------

define void @unit_stride_fp(ptr noalias %a, ptr noalias %b, ptr noalias %c, i64 %n) {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %bp = getelementptr inbounds float, ptr %b, i64 %iv
  %cp = getelementptr inbounds float, ptr %c, i64 %iv
  %bv = load float, ptr %bp, align 4
  %cv = load float, ptr %cp, align 4
  %sum = fadd float %bv, %cv
  %ap = getelementptr inbounds float, ptr %a, i64 %iv
  store float %sum, ptr %ap, align 4
  %iv.next = add i64 %iv, 1
  %cmp = icmp ne i64 %iv.next, %n
  br i1 %cmp, label %loop, label %exit

exit:
  ret void
}

; CHECK: "function":"unit_stride_fp"
; CHECK-DAG: "fp_ops":1
; CHECK-DAG: "bytes_loaded":8
; CHECK-DAG: "bytes_stored":4
; CHECK-DAG: "num_unit_stride_accesses":3
; CHECK-DAG: "num_invariant_accesses":0
; CHECK-DAG: "num_strided_accesses":0
; CHECK-DAG: "num_irregular_accesses":0
; CHECK-DAG: "bytes_streamed":12

; ---------------------------------------------------------------------
; A simple FP sum reduction, plus its own induction variable.
; ---------------------------------------------------------------------

define float @fp_reduction(ptr noalias %a, i64 %n) {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi float [ 0.000000e+00, %entry ], [ %sum.next, %loop ]
  %ap = getelementptr inbounds float, ptr %a, i64 %iv
  %av = load float, ptr %ap, align 4
  %sum.next = fadd float %sum, %av
  %iv.next = add i64 %iv, 1
  %cmp = icmp ne i64 %iv.next, %n
  br i1 %cmp, label %loop, label %exit

exit:
  %result = phi float [ %sum.next, %loop ]
  ret float %result
}

; CHECK: "function":"fp_reduction"
; CHECK-DAG: "num_reduction_phis":1
; CHECK-DAG: "num_fp_reductions":1
; CHECK-DAG: "num_induction_phis":1
; CHECK-DAG: "num_other_recurrences":0

; ---------------------------------------------------------------------
; Indirect access a[b[i]]: b[i] is unit stride, but a[idx]'s pointer
; depends on a loaded value, not an affine function of the loop -- SCEV
; can't give it a SCEVAddRecExpr, so both the load and the store through
; it are irregular.
; ---------------------------------------------------------------------

define void @indirect_access(ptr noalias %a, ptr noalias %b, i64 %n) {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %bp = getelementptr inbounds i64, ptr %b, i64 %iv
  %idx = load i64, ptr %bp, align 8
  %ap = getelementptr inbounds i32, ptr %a, i64 %idx
  %av = load i32, ptr %ap, align 4
  %sum = add i32 %av, 1
  store i32 %sum, ptr %ap, align 4
  %iv.next = add i64 %iv, 1
  %cmp = icmp ne i64 %iv.next, %n
  br i1 %cmp, label %loop, label %exit

exit:
  ret void
}

; CHECK: "function":"indirect_access"
; CHECK-DAG: "num_unit_stride_accesses":1
; CHECK-DAG: "num_irregular_accesses":2

; ---------------------------------------------------------------------
; An invariant load (the same pointer every iteration) alongside a
; unit-stride load+store.
; ---------------------------------------------------------------------

define void @invariant_load(ptr noalias %a, ptr noalias %p, i64 %n) {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %x = load float, ptr %p, align 4
  %ap = getelementptr inbounds float, ptr %a, i64 %iv
  %av = load float, ptr %ap, align 4
  %sum = fadd float %av, %x
  store float %sum, ptr %ap, align 4
  %iv.next = add i64 %iv, 1
  %cmp = icmp ne i64 %iv.next, %n
  br i1 %cmp, label %loop, label %exit

exit:
  ret void
}

; CHECK: "function":"invariant_load"
; CHECK-DAG: "num_invariant_accesses":1
; CHECK-DAG: "num_unit_stride_accesses":2
