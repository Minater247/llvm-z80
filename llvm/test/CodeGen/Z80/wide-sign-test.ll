; RUN: llc -mtriple=z80 -verify-machineinstrs < %s | FileCheck %s

define i1 @negative(i32 %x) {
; CHECK-LABEL: negative:
; CHECK: bit 7, b
; CHECK-NEXT: jr nz,
  %negative = icmp slt i32 %x, 0
  ret i1 %negative
}

define i1 @nonnegative(ptr %x) {
; CHECK-LABEL: nonnegative:
; CHECK: bit 7, h
; CHECK-NEXT: jr z,
  %value = load i64, ptr %x, align 1
  %positive = icmp sgt i64 %value, -1
  ret i1 %positive
}
