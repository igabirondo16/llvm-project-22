; Tests the PERFOGRAPH-style graph LoopSamplePrinterPass writes under
; "perfograph" with -emit-loop-perfographs (see Perfograph/GraphBuilder.h).

; RUN: rm -rf %t && mkdir -p %t

; Scenario 1: forced VF=4 with a scalar remainder -- one graph merges both IR
; loops and the blocks between them, with per-loop hints and trip counts.
; RUN: opt -disable-output -passes='function(stamp-loop-ids,loop-vectorize,emit-loop-samples)' -stamp-loop-ids -force-vector-width=4 -force-vector-interleave=1 -emit-loop-samples=%t/vec -emit-loop-perfographs %s
; RUN: cat %t/vec/*.jsonl | FileCheck --check-prefix=VEC %s

; Scenario 2: without -emit-loop-perfographs there is no perfograph at all.
; RUN: opt -disable-output -passes='emit-loop-samples' -emit-loop-samples=%t/none %s
; RUN: cat %t/none/*.jsonl | FileCheck --check-prefix=NONE %s

target datalayout = "e-m:e-i64:64-n32:64-v128:128:128"

define void @scale(ptr noalias %a, i64 %n) {
entry:
  %guard = icmp sgt i64 %n, 0
  br i1 %guard, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr %a, i64 %i
  %v = load float, ptr %p, align 4
  %m = fmul float %v, 2.500000e-01
  store float %m, ptr %p, align 4
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; One line per source loop; the graph is compact JSON on that line.
; VEC: "perfograph":{"name":"scale","source":null,"loops":[
; VEC-SAME: {"index":0,"depth":1,"header":"%vector.body","innermost":true,"trip":{"exact":null,"max":null,"multiple":1,"backedge_taken":"((-4 + (4 * (%n /u 4))<nuw>) /u 4)"},"hints":{"vectorized":true,"unroll_disable":false,"unroll_enable":false,"unroll_full":false,"unroll_runtime_disable":true,"unroll_count":null}}
; VEC-SAME: {"index":1,"depth":1,"header":"%loop","innermost":true,
; VEC-SAME: "blocks":[{"name":"%vector.body","role":{"loop":0,"header":true,"latch":true,"exiting":true,"nesting":0}},{"name":"%middle.block","role":{"loop":-1,
; VEC-SAME: {"name":"%scalar.ph","role":{"loop":-1,
; VEC-SAME: {"name":"%loop","role":{"loop":1,"header":true,"latch":true,"exiting":true,"nesting":0}}]
; Instruction nodes come first, then per-use constants, then SCEV nodes.
; Layer 7: the exit compare keeps its predicate; layers 3/4: the splatted 0.25
; keeps its value and its width; layer 6: recurrences and trip nodes.
; VEC-SAME: "kind":"instruction","text":"icmp eq"
; VEC-SAME: "kind":"constant","text":"<x float>","full_text":"","block":0,"value":"0.25","vector_width":4}
; VEC-SAME: "kind":"scev","text":"addrec"
; VEC-SAME: "kind":"scev","text":"trip"
; VEC-SAME: "edges":[

; NONE-NOT: "perfograph"
