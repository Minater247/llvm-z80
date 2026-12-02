; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s
; RUN: %python %S/Inputs/conditional-page-step.py llc %s %t.dir
;
; A conditional page increment keeps the low byte and changes the high byte
; directly, without materializing a word containing zero or 256.
target triple = "z80"
define i16 @page_step(i16 %cursor, i16 %test) optsize minsize {
; CHECK-LABEL: page_step:
; CHECK-NOT: add hl
; CHECK: jr
; CHECK: inc h
; CHECK: ret
  %condition = icmp eq i16 %test, 0
  %bit = zext i1 %condition to i16
  %amount = shl i16 %bit, 8
  %result = add i16 %cursor, %amount
  ret i16 %result
}
