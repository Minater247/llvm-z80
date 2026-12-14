; RUN: llc -verify-machineinstrs -stop-after=ir-translator %s -o - | FileCheck %s
; RUN: llc -verify-machineinstrs %s -o /dev/null
target triple = "z80"

@out = external global i8

; CHECK-LABEL: define i8 @independent(
; CHECK: %saved = and i8
; CHECK-NEXT: %value = xor i8
; CHECK-NEXT: store volatile i8 %value
define i8 @independent(i8 %x, i8 %y) {
  %value = xor i8 %x, %y
  %saved = and i8 %x, 7
  store volatile i8 %value, ptr @out
  ret i8 %saved
}

; CHECK-LABEL: define i16 @dependent(
; CHECK: %sum = add i16
; CHECK-NEXT: %value = trunc i16 %sum
; CHECK-NEXT: %saved = and i16 %sum
; CHECK-NEXT: store volatile i8 %value
define i16 @dependent(i16 %x, i16 %y) {
  %sum = add i16 %x, %y
  %value = trunc i16 %sum to i8
  %saved = and i16 %sum, 256
  store volatile i8 %value, ptr @out
  ret i16 %saved
}
