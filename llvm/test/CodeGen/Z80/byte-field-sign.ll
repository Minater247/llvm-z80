; RUN: llc -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/byte-field-sign.py %t.s
; RUN: llc -regalloc=greedy -mattr=+alternate-regs -verify-machineinstrs %s -o %t.bank.s
; RUN: %python %S/Inputs/byte-field-sign.py %t.bank.s
target triple = "z80"

; CHECK-LABEL: narrow:
; CHECK: and 15
; CHECK-NEXT: xor 8
; CHECK-NEXT: add a, -8
; CHECK: ret
define i8 @narrow(i8 %x) minsize optsize {
  %a = shl i8 %x, 4
  %b = ashr i8 %a, 4
  ret i8 %b
}

; CHECK-LABEL: promoted:
; CHECK: and 31
; CHECK-NEXT: xor 16
; CHECK-NEXT: add a, -16
define i8 @promoted(i8 %x) {
  %wide = zext i8 %x to i16
  %a = shl i16 %wide, 11
  %b = ashr i16 %a, 11
  %r = trunc i16 %b to i8
  ret i8 %r
}

; CHECK-LABEL: unequal:
; CHECK: sra
define i8 @unequal(i8 %x) {
  %a = shl i8 %x, 3
  %b = ashr i8 %a, 4
  ret i8 %b
}
