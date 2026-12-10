; Tests LoopSamplePrinterPass (-emit-loop-samples=<dir>), the merged
; successor to LoopFeaturePrinterPass/LoopIR2VecPrinterPass. Each row is
; the JSON written to <dir>/<hash>-<pid>.jsonl; FileCheck reads it back via
; `cat` since the exact filename isn't predictable from the test.

; RUN: rm -rf %t && mkdir -p %t

; Scenario 1 (@scalar_only) and scenario 3 (@caller, inlined twice) need no
; vectorization or stamping -- a single pipeline covers both.
; RUN: opt -disable-output -passes='emit-loop-samples' -emit-loop-samples=%t/basic %s
; RUN: cat %t/basic/*.jsonl | FileCheck --check-prefix=SCALAR %s
; RUN: cat %t/basic/*.jsonl | FileCheck --check-prefix=INLINED %s

; Scenario 2: forced VF=4, IC=2, with a scalar remainder, vocabulary present.
; RUN: opt -disable-output -passes='require<ir2vec-vocab>,function(stamp-loop-ids,loop-vectorize,emit-loop-samples)' -stamp-loop-ids -force-vector-width=4 -force-vector-interleave=2 -ir2vec-vocab-path=%S/Inputs/dummy_3D_vocab.json -emit-loop-samples=%t/vec %s
; RUN: cat %t/vec/*.jsonl | FileCheck --check-prefix=VEC %s

; Scenario 4: same as scenario 2 but with no vocabulary -- no embedding field
; anywhere in the output.
; RUN: opt -disable-output -passes='function(stamp-loop-ids,loop-vectorize,emit-loop-samples)' -stamp-loop-ids -force-vector-width=4 -force-vector-interleave=2 -emit-loop-samples=%t/novocab %s
; RUN: cat %t/novocab/*.jsonl | FileCheck --check-prefix=NOVOCAB %s

target datalayout = "e-m:e-i64:64-n32:64-v128:128:128"

; ---------------------------------------------------------------------
; Scenario 1: a loop that is never vectorized -- only the scalar slot is
; present, and with no usable location at all it gets a synthetic, unique
; key (Stamped=false).
; ---------------------------------------------------------------------

define void @scalar_only(ptr %a, i64 %n) {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %gep = getelementptr inbounds i32, ptr %a, i64 %iv
  store i32 1, ptr %gep, align 4
  %iv.next = add i64 %iv, 1
  %cmp = icmp ne i64 %iv.next, %n
  br i1 %cmp, label %loop, label %exit

exit:
  ret void
}

; SCALAR: "function":"scalar_only"
; SCALAR-SAME: "hedatu_loop_id":"<unknown>:0:0#1"
; SCALAR-SAME: "origin_function":""
; SCALAR-SAME: "inlined_at":""
; SCALAR-SAME: "stamped":false,"ambiguous":false
; SCALAR-SAME: "main_vector":{"present":false}
; SCALAR-SAME: "epilogue_vector":{"present":false}
; SCALAR-SAME: "scalar":{"present":true,"ir_loop_header":"loop"
; SCALAR-NOT: vocab_dim

; ---------------------------------------------------------------------
; Scenario 2 / 4: forced VF=4, IC=2, scalar remainder present.
; ---------------------------------------------------------------------

define void @vec_with_remainder(ptr nocapture %a, i64 %n) {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %gep = getelementptr inbounds i32, ptr %a, i64 %iv
  store i32 1, ptr %gep, align 4
  %iv.next = add i64 %iv, 1
  %cmp = icmp ne i64 %iv.next, %n
  br i1 %cmp, label %loop, label %exit

exit:
  ret void
}

; VEC: "function":"vec_with_remainder"
; VEC-SAME: "stamped":true
; VEC-SAME: "ambiguous":false
; VEC: "main_vector":{"present":true
; VEC-SAME: "features":{
; VEC-SAME: "unroll_features":{"vf":4,"ic":2,
; VEC-SAME: "load_i8_scalar":
; VEC-SAME: "store_other_vector":
; VEC-SAME: "o3_unroll_count":
; VEC-SAME: "fits_partial_x2":
; VEC-SAME: "remainder_frac_x64":
; VEC-SAME: "tc_expr_size":
; VEC-SAME: "lai_num_runtime_checks":
; VEC-SAME: "body_sum":[
; VEC: "epilogue_vector":{"present":false}
; VEC: "scalar":{"present":true
; VEC-SAME: "unroll_features":{"vf":1,"ic":1,
; VEC: "live_in_sum":[
; VEC-SAME: "vocab_dim":3,"ir2vec_kind":"symbolic"

; NOVOCAB: "function":"vec_with_remainder"
; NOVOCAB-SAME: "stamped":true
; NOVOCAB: "main_vector":{"present":true
; NOVOCAB: "scalar":{"present":true
; NOVOCAB-NOT: body_sum
; NOVOCAB-NOT: live_in_sum
; NOVOCAB-NOT: vocab_dim
; NOVOCAB-NOT: ir2vec_kind

; ---------------------------------------------------------------------
; Scenario 3: @callee's loop inlined twice into @caller, at two different
; call sites -- same hedatu_loop_id (same source loop), different
; inlined_at, so two separate rows.
; ---------------------------------------------------------------------

define void @caller(ptr %a, i64 %n) !dbg !4 {
entry:
  br label %loop1

loop1:
  %iv1 = phi i64 [ 0, %entry ], [ %iv1.next, %loop1 ]
  %gep1 = getelementptr inbounds i32, ptr %a, i64 %iv1
  store i32 1, ptr %gep1, align 4, !dbg !20
  %iv1.next = add i64 %iv1, 1
  %cmp1 = icmp ne i64 %iv1.next, %n
  br i1 %cmp1, label %loop1, label %mid, !dbg !20

mid:
  br label %loop2

loop2:
  %iv2 = phi i64 [ 0, %mid ], [ %iv2.next, %loop2 ]
  %gep2 = getelementptr inbounds i32, ptr %a, i64 %iv2
  store i32 2, ptr %gep2, align 4, !dbg !21
  %iv2.next = add i64 %iv2, 1
  %cmp2 = icmp ne i64 %iv2.next, %n
  br i1 %cmp2, label %loop2, label %exit, !dbg !21

exit:
  ret void
}

; Both loops share the callee's own (pre-inline) line:col, so the same
; hedatu_loop_id -- but different inlined_at call sites, so two rows.
; INLINED: "function":"caller","hedatu_loop_id":"/tmp/caller.c:5:3"
; INLINED-SAME: "origin_function":"","inlined_at":"/tmp/caller.c:10:0"
; INLINED: "function":"caller","hedatu_loop_id":"/tmp/caller.c:5:3"
; INLINED-SAME: "origin_function":"","inlined_at":"/tmp/caller.c:20:0"

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, emissionKind: FullDebug)
!1 = !DIFile(filename: "caller.c", directory: "/tmp")
!2 = !{i32 2, !"Dwarf Version", i32 4}
!3 = !{i32 1, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "caller", scope: !1, file: !1, unit: !0, type: !5, retainedNodes: !6)
!5 = !DISubroutineType(types: !6)
!6 = !{}
!7 = distinct !DISubprogram(name: "callee", scope: !1, file: !1, unit: !0, type: !5, retainedNodes: !6)
!10 = !DILocation(line: 10, scope: !4)
!11 = !DILocation(line: 20, scope: !4)
!20 = !DILocation(line: 5, column: 3, scope: !7, inlinedAt: !10)
!21 = !DILocation(line: 5, column: 3, scope: !7, inlinedAt: !11)
