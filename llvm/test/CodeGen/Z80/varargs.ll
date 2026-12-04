; RUN: llc -mtriple=z80 -verify-machineinstrs %s -o - | FileCheck %s

declare void @llvm.va_start.p0(ptr)
declare void @llvm.va_end.p0(ptr)

define i16 @next_word(i16 %fixed, ...) {
; CHECK-LABEL: next_word:
  %list = alloca ptr, align 1
  call void @llvm.va_start.p0(ptr %list)
  %word = va_arg ptr %list, i16
  call void @llvm.va_end.p0(ptr %list)
  ret i16 %word
}

define i16 @pass_word(i16 %word) {
; CHECK-LABEL: pass_word:
; CHECK: push de
; CHECK-NEXT: ld de, 3
; CHECK-NEXT: call next_word
  %result = call i16 (i16, ...) @next_word(i16 3, i16 %word)
  ret i16 %result
}
