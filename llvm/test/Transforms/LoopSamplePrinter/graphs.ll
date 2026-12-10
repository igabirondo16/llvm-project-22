; Tests the ProGraML-style loop graph LoopSamplePrinterPass writes under
; "graph" with -emit-loop-graphs (see LoopGraphBuilder.h).

; RUN: rm -rf %t && mkdir -p %t

; Scenario 1: a scalar reduction, checked node for node and edge for edge.
; RUN: opt -disable-output -passes='emit-loop-samples' -emit-loop-samples=%t/scalar -emit-loop-graphs %s
; RUN: cat %t/scalar/*.jsonl | FileCheck --check-prefix=SCALAR %s

; Scenario 2: forced VF=4 with a scalar remainder -- the glue blocks join the
; region, and only the slice of the preheader that feeds its branch is kept.
; RUN: opt -disable-output -passes='function(stamp-loop-ids,loop-vectorize,emit-loop-samples)' -stamp-loop-ids -force-vector-width=4 -force-vector-interleave=1 -emit-loop-samples=%t/vec -emit-loop-graphs -emit-loop-graph-full-text %s
; RUN: cat %t/vec/*.jsonl | FileCheck --check-prefix=VEC %s

; Scenario 3: without -emit-loop-graphs there is no graph at all.
; RUN: opt -disable-output -passes='emit-loop-samples' -emit-loop-samples=%t/nograph %s
; RUN: cat %t/nograph/*.jsonl | FileCheck --check-prefix=NOGRAPH %s

target datalayout = "e-m:e-i64:64-n32:64-v128:128:128"

; ---------------------------------------------------------------------
; Scenario 1. Nodes 0-7 are the instructions; the latch's successor 0 is
; the header (a Back edge) and successor 1 leaves the region (EXIT, node 8).
; Every use of an instruction result gets its own variable node; %a and %n
; are deduplicated live-ins; %s.next is used by the ret after the loop, so it
; also feeds EXIT through live-out node 23.
; ---------------------------------------------------------------------

define i32 @sum(ptr %a, i64 %n) {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %s = phi i32 [ 0, %entry ], [ %s.next, %loop ]
  %gep = getelementptr inbounds i32, ptr %a, i64 %iv
  %v = load i32, ptr %gep, align 4
  %s.next = add i32 %s, %v
  %iv.next = add i64 %iv, 1
  %cmp = icmp ne i64 %iv.next, %n
  br i1 %cmp, label %loop, label %exit

exit:
  ret i32 %s.next
}

; SCALAR:      "function":"sum"
; SCALAR-SAME: "graph":{"num_region_blocks":1,"num_glue_blocks":0,
; SCALAR-SAME: "node_kind":[0,0,0,0,0,0,0,0,3,2,1,2,1,1,1,1,1,1,1,2,1,1,1,1],
; SCALAR-SAME: "node_role":[2,2,2,2,2,2,2,2,4,4,2,4,2,4,2,2,2,2,2,4,2,4,2,2],
; SCALAR-SAME: "node_text":["phi","phi","getelementptr i32","load i32","add","add","icmp ne","br","[exit]","i64","i64","i32","i32","ptr","i64","ptr","i32","i32","i64","i64","i64","i64","i1","i32"],
; SCALAR-SAME: "edges":{{\[\[}}0,0,1,0],[0,1,2,0],[0,2,3,0],[0,3,4,0],[0,4,5,0],[0,5,6,0],[0,6,7,0],[2,7,0,0],[0,7,8,1],
; SCALAR-SAME: [1,9,0,0],[1,5,10,0],[1,10,0,1],[1,11,1,0],[1,4,12,0],[1,12,1,1],
; SCALAR-SAME: [1,13,2,0],[1,0,14,0],[1,14,2,1],[1,2,15,0],[1,15,3,0],
; SCALAR-SAME: [1,1,16,0],[1,16,4,0],[1,3,17,0],[1,17,4,1],
; SCALAR-SAME: [1,0,18,0],[1,18,5,0],[1,19,5,1],[1,5,20,0],[1,20,6,0],[1,21,6,1],
; SCALAR-SAME: [1,6,22,0],[1,22,7,0],[1,4,23,0],[1,23,8,0]]}

; NOGRAPH:     "function":"sum"
; NOGRAPH-NOT: "graph"

; ---------------------------------------------------------------------
; Scenario 2. The vectorizer ends %entry with its minimum-iterations check;
; %unrelated and its store run before the loop and must not be in the
; graph. The region is entry, vector.ph, vector.body, middle.block,
; scalar.ph and the scalar loop: four glue blocks. The resume phi in
; scalar.ph is what carries the vector loop's progress into the remainder.
; ---------------------------------------------------------------------

define void @vec(ptr noalias %a, ptr noalias %g, i64 %n, i32 %x) {
entry:
  %unrelated = mul i32 %x, 7
  store i32 %unrelated, ptr %g, align 4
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

; VEC:      "function":"vec"
; VEC-SAME: "main_vector":{"present":true
; VEC-SAME: "scalar":{"present":true
; VEC-SAME: "graph":{"num_region_blocks":6,"num_glue_blocks":4,
; VEC-SAME: "node_text":["icmp ult","br",
; VEC-SAME: "store <4 x i32>"
; VEC-SAME: "node_full_text":["%min.iters.check = icmp ult i64 %n, 4",
; VEC-SAME: "%bc.resume.val = phi i64
; VEC-NOT:  %unrelated
