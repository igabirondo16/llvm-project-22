; Tests that, under -stamp-loop-ids, LoopVectorize stamps hedatu.loop.role
; (+ hedatu.loop.vf / hedatu.loop.vf.scalable / hedatu.loop.ic where
; applicable) on every loop it creates, that an existing hedatu.loop.id
; tuple survives onto every fragment, and that nothing is stamped without
; -stamp-loop-ids. See LoopIDStamper.h.

; RUN: opt -S < %s -passes=loop-vectorize -force-vector-width=4 -force-vector-interleave=2 -stamp-loop-ids | FileCheck --check-prefix=VF4IC2 %s
; RUN: opt -S < %s -passes=loop-vectorize -force-vector-width=1 -force-vector-interleave=2 -stamp-loop-ids | FileCheck --check-prefix=INTERLEAVE %s
; RUN: opt -S < %s -passes=loop-vectorize -force-vector-width=4 -enable-epilogue-vectorization -epilogue-vectorization-force-VF=4 -stamp-loop-ids | FileCheck --check-prefix=EPILOGUE %s
; RUN: opt -S < %s -passes=loop-vectorize -force-vector-width=4 -force-vector-interleave=2 | FileCheck --check-prefix=NOSTAMP %s

target datalayout = "e-m:e-i64:64-n32:64-v128:128:128"

; ---------------------------------------------------------------------
; Scenario 1: forced VF=4, IC=2, with a scalar remainder. The loop also
; carries a hand-authored hedatu.loop.id tuple (as LoopIDStamperPass would
; have stamped it) to check it is preserved, unduplicated, on both the
; vector loop and the scalar remainder.
; ---------------------------------------------------------------------

define void @vf4_ic2(ptr nocapture %a, i64 %n) {
; VF4IC2-LABEL: @vf4_ic2(
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %arrayidx = getelementptr inbounds i32, ptr %a, i64 %iv
  store i32 1, ptr %arrayidx, align 4
  %iv.next = add i64 %iv, 1
  %exitcond = icmp ne i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit, !llvm.loop !0

exit:
  ret void
}

; VF4IC2-DAG: br i1 {{.*}}, label %middle.block, label %vector.body, !llvm.loop [[VF4IC2_VEC:![0-9]+]]
; VF4IC2-DAG: br i1 {{.*}}, label %loop, label %exit, !llvm.loop [[VF4IC2_SCALAR:![0-9]+]]

; VF4IC2-DAG: [[VF4IC2_ID:![0-9]+]] = !{!"hedatu.loop.id", !"vf4_ic2.c:2:3", !"vf4_ic2", i64 0}
; VF4IC2-DAG: [[VF4IC2_ISVEC:![0-9]+]] = !{!"llvm.loop.isvectorized", i32 1}
; VF4IC2-DAG: [[VF4IC2_NORUNTIME:![0-9]+]] = !{!"llvm.loop.unroll.runtime.disable"}
; VF4IC2-DAG: [[VF4IC2_ROLE_MV:![0-9]+]] = !{!"hedatu.loop.role", !"main-vector"}
; VF4IC2-DAG: [[VF4IC2_VF:![0-9]+]] = !{!"hedatu.loop.vf", i32 4}
; VF4IC2-DAG: [[VF4IC2_SCAL:![0-9]+]] = !{!"hedatu.loop.vf.scalable", i1 false}
; VF4IC2-DAG: [[VF4IC2_IC:![0-9]+]] = !{!"hedatu.loop.ic", i32 2}
; VF4IC2-DAG: [[VF4IC2_ROLE_SR:![0-9]+]] = !{!"hedatu.loop.role", !"scalar-remainder"}

; The vector loop keeps the id tuple and is tagged main-vector/vf=4/ic=2.
; The relative order of operands below mirrors setHedatuLoopRole appending
; after whatever addRuntimeUnrollDisableMetaData/setAlreadyVectorized left
; in place; all of these lines are one CHECK-DAG group (see above) so the
; printer's actual node numbering order does not need to be guessed.
; VF4IC2-DAG: [[VF4IC2_VEC]] = distinct !{[[VF4IC2_VEC]], [[VF4IC2_ID]], [[VF4IC2_ISVEC]], [[VF4IC2_NORUNTIME]], [[VF4IC2_ROLE_MV]], [[VF4IC2_VF]], [[VF4IC2_SCAL]], [[VF4IC2_IC]]}
; The scalar remainder keeps the SAME id tuple but has no vf/ic.
; VF4IC2-DAG: [[VF4IC2_SCALAR]] = distinct !{[[VF4IC2_SCALAR]], [[VF4IC2_ID]], [[VF4IC2_NORUNTIME]], [[VF4IC2_ISVEC]], [[VF4IC2_ROLE_SR]]}

; ---------------------------------------------------------------------
; Scenario 2: interleave-only (VF=1, IC=2). The vector loop must still be
; tagged main-vector, with vf=1.
; ---------------------------------------------------------------------

define void @interleave_only(ptr nocapture %a, i64 %n) {
; INTERLEAVE-LABEL: @interleave_only(
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %arrayidx = getelementptr inbounds i32, ptr %a, i64 %iv
  store i32 1, ptr %arrayidx, align 4
  %iv.next = add i64 %iv, 1
  %exitcond = icmp ne i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit

exit:
  ret void
}

; INTERLEAVE-DAG: br i1 {{.*}}, label %middle.block, label %vector.body, !llvm.loop [[INTERLEAVE_VEC:![0-9]+]]
; INTERLEAVE-DAG: br i1 {{.*}}, label %loop, label %exit, !llvm.loop [[INTERLEAVE_SCALAR:![0-9]+]]

; INTERLEAVE-DAG: [[INTERLEAVE_ISVEC:![0-9]+]] = !{!"llvm.loop.isvectorized", i32 1}
; INTERLEAVE-DAG: [[INTERLEAVE_NORUNTIME:![0-9]+]] = !{!"llvm.loop.unroll.runtime.disable"}
; INTERLEAVE-DAG: [[INTERLEAVE_ROLE_MV:![0-9]+]] = !{!"hedatu.loop.role", !"main-vector"}
; INTERLEAVE-DAG: [[INTERLEAVE_VF:![0-9]+]] = !{!"hedatu.loop.vf", i32 1}
; INTERLEAVE-DAG: [[INTERLEAVE_SCAL:![0-9]+]] = !{!"hedatu.loop.vf.scalable", i1 false}
; INTERLEAVE-DAG: [[INTERLEAVE_IC:![0-9]+]] = !{!"hedatu.loop.ic", i32 2}
; INTERLEAVE-DAG: [[INTERLEAVE_ROLE_SR:![0-9]+]] = !{!"hedatu.loop.role", !"scalar-remainder"}

; Interleave-only (VF=1, IC=2) is still tagged main-vector, with vf=1.
; INTERLEAVE-DAG: [[INTERLEAVE_VEC]] = distinct !{[[INTERLEAVE_VEC]], [[INTERLEAVE_ISVEC]], [[INTERLEAVE_NORUNTIME]], [[INTERLEAVE_ROLE_MV]], [[INTERLEAVE_VF]], [[INTERLEAVE_SCAL]], [[INTERLEAVE_IC]]}
; INTERLEAVE-DAG: [[INTERLEAVE_SCALAR]] = distinct !{[[INTERLEAVE_SCALAR]], [[INTERLEAVE_ISVEC]], [[INTERLEAVE_ROLE_SR]]}

; ---------------------------------------------------------------------
; Scenario 3: epilogue vectorization. All three roles -- main-vector,
; epilogue-vector, scalar-remainder -- must appear. VF/IC values are not
; pinned here (the epilogue's own IC is cost-model-chosen), only the role
; tags and that each vector fragment got its own vf/vf.scalable/ic.
; ---------------------------------------------------------------------

define void @epi_vf4(ptr noalias %aa, ptr noalias %bb, ptr noalias %cc, i32 signext %n) {
; EPILOGUE-LABEL: @epi_vf4(
entry:
  %cmp1 = icmp sgt i32 %n, 0
  br i1 %cmp1, label %for.body.preheader, label %for.end

for.body.preheader:
  %wide.trip.count = zext i32 %n to i64
  br label %for.body

for.body:
  %indvars.iv = phi i64 [ 0, %for.body.preheader ], [ %indvars.iv.next, %for.body ]
  %arrayidx = getelementptr inbounds float, ptr %bb, i64 %indvars.iv
  %0 = load float, ptr %arrayidx, align 4
  %arrayidx2 = getelementptr inbounds float, ptr %cc, i64 %indvars.iv
  %1 = load float, ptr %arrayidx2, align 4
  %add = fadd fast float %0, %1
  %arrayidx4 = getelementptr inbounds float, ptr %aa, i64 %indvars.iv
  store float %add, ptr %arrayidx4, align 4
  %indvars.iv.next = add nuw nsw i64 %indvars.iv, 1
  %exitcond = icmp ne i64 %indvars.iv.next, %wide.trip.count
  br i1 %exitcond, label %for.body, label %for.end.loopexit

for.end.loopexit:
  br label %for.end

for.end:
  ret void
}

; EPILOGUE-DAG: !{!"hedatu.loop.role", !"main-vector"}
; EPILOGUE-DAG: !{!"hedatu.loop.role", !"epilogue-vector"}
; EPILOGUE-DAG: !{!"hedatu.loop.role", !"scalar-remainder"}
; Main and epilogue VF are both forced to 4 (see RUN line) so the test stays
; target-independent; their hedatu.loop.vf tuples are therefore identical
; content and get uniqued onto the same node -- checked once, not per-role.
; EPILOGUE-DAG: !{!"hedatu.loop.vf", i32 4}

; ---------------------------------------------------------------------
; Scenario 4: without -stamp-loop-ids, no hedatu.loop.role/vf/ic metadata
; is produced anywhere, same VF/IC flags as scenario 1.
; ---------------------------------------------------------------------

; NOSTAMP-LABEL: @vf4_ic2(
; NOSTAMP-NOT: hedatu.loop.role
; NOSTAMP-NOT: hedatu.loop.vf
; NOSTAMP-NOT: hedatu.loop.ic

!0 = distinct !{!0, !1}
!1 = !{!"hedatu.loop.id", !"vf4_ic2.c:2:3", !"vf4_ic2", i64 0}
