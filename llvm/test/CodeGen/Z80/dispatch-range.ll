; RUN: llc -stop-after=z80-prelegalizer-combiner -verify-machineinstrs %s -o - | FileCheck %s
target triple = "z80"

; The missing case still reaches the default through the table. Only the
; unbounded input can reach it by indexing past the end of the table.
; CHECK-LABEL: name: bounded
; CHECK-NOT: G_BRCOND
; CHECK: G_BRJT
define i8 @bounded(i8 %x) minsize optsize {
entry:
  %index = lshr i8 %x, 5
  switch i8 %index, label %other [
    i8 0, label %case0
    i8 1, label %case1
    i8 2, label %case2
    i8 3, label %case3
    i8 5, label %case5
    i8 6, label %case6
    i8 7, label %case7
  ]
case0:
  ret i8 2
case1:
  ret i8 3
case2:
  ret i8 4
case3:
  ret i8 5
case5:
  ret i8 7
case6:
  ret i8 8
case7:
  ret i8 9
other:
  ret i8 %x
}

; CHECK-LABEL: name: unbounded
; CHECK: G_BRCOND
; CHECK: G_BRJT
define i8 @unbounded(i8 %x) minsize optsize {
entry:
  switch i8 %x, label %other [
    i8 0, label %case0
    i8 1, label %case1
    i8 2, label %case2
    i8 3, label %case3
    i8 5, label %case5
    i8 6, label %case6
    i8 7, label %case7
  ]
case0:
  ret i8 2
case1:
  ret i8 3
case2:
  ret i8 4
case3:
  ret i8 5
case5:
  ret i8 7
case6:
  ret i8 8
case7:
  ret i8 9
other:
  ret i8 %x
}
