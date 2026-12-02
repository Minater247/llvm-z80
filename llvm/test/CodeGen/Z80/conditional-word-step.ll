; RUN: llc -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/conditional-word-step.py llc %s

target triple = "z80"

; CHECK-LABEL: advance_eq:
; CHECK-NOT: sbc
; CHECK: jr
; CHECK: inc{{.*}}hl
; CHECK: ret
define i16 @advance_eq(i16 %cursor, i16 %test) optsize minsize {
  %condition = icmp eq i16 %test, 0
  %amount = zext i1 %condition to i16
  %result = add i16 %cursor, %amount
  ret i16 %result
}

; CHECK-LABEL: advance_ult:
; CHECK: jr
; CHECK: inc
; CHECK: ret
define i16 @advance_ult(i16 %cursor, i16 %test) optsize minsize {
  %condition = icmp ult i16 %test, 256
  %amount = zext i1 %condition to i16
  %result = add i16 %cursor, %amount
  ret i16 %result
}

; CHECK-LABEL: advance_commuted:
; CHECK: jr
; CHECK: inc{{.*}}hl
; CHECK: ret
define i16 @advance_commuted(i16 %cursor, i16 %test) optsize minsize {
  %condition = icmp eq i16 %test, 0
  %amount = zext i1 %condition to i16
  %result = add i16 %amount, %cursor
  ret i16 %result
}

; A shared extension remains available to its other consumer.
@condition_value = global i16 0, align 1
define i16 @shared_condition(i16 %cursor, i16 %test) optsize minsize {
  %condition = icmp eq i16 %test, 0
  %amount = zext i1 %condition to i16
  store volatile i16 %amount, ptr @condition_value, align 1
  %result = add i16 %cursor, %amount
  ret i16 %result
}
