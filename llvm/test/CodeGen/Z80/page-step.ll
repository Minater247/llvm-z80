; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s
; RUN: %python %S/Inputs/page-step.py llc %s %t.dir

target triple = "z80"
define i16 @page_step(i16 %cursor) optsize minsize {
; CHECK-LABEL: page_step:
; CHECK-NOT: add hl
; CHECK: inc h
; CHECK: ret
  %next = add i16 %cursor, 256
  ret i16 %next
}
