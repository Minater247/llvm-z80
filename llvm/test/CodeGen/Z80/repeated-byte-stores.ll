; RUN: llc -stop-after=instruction-select %s -o - | FileCheck %s
; RUN: %python %S/Inputs/repeated-byte-stores.py llc %s %t.dir
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o /dev/null
;
; Repeating a loaded byte keeps its source address eligible for BC/DE.
; The second store consumes the original byte even when the first store
; overwrites the source or an intervening access uses the accumulator.
target triple = "z80"

; CHECK-LABEL: name: repeat
; CHECK: $a = LD8ap
; CHECK: RET16
define void @repeat(ptr %source, ptr %destination, i8 %count) minsize optsize {
entry:
  %empty = icmp eq i8 %count, 0
  br i1 %empty, label %exit, label %loop
loop:
  %src = phi ptr [ %source, %entry ], [ %nextsrc, %loop ]
  %dst = phi ptr [ %destination, %entry ], [ %nextdst, %loop ]
  %remaining = phi i8 [ %count, %entry ], [ %nextcount, %loop ]
  %value = load volatile i8, ptr %src
  store volatile i8 %value, ptr %dst
  %second = getelementptr i8, ptr %dst, i16 1
  store volatile i8 %value, ptr %second
  %nextsrc = getelementptr i8, ptr %src, i16 1
  %nextdst = getelementptr i8, ptr %dst, i16 2
  %nextcount = sub i8 %remaining, 1
  %done = icmp eq i8 %nextcount, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}
