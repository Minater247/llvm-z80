; RUN: llc -mtriple=z80 -verify-machineinstrs %s -o - | FileCheck %s

declare void @consume()

define void @test_low_bit(ptr %p) {
; CHECK-LABEL: test_low_bit:
; CHECK: bit 0,
  %word = load volatile i16, ptr %p, align 1
  %bit = trunc i16 %word to i1
  br i1 %bit, label %call, label %ret
call:
  call void @consume()
  br label %ret
ret:
  ret void
}
