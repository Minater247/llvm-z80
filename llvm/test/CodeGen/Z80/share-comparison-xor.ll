; RUN: llc -mtriple=z80 -verify-machineinstrs %s -o - | FileCheck %s
; CHECK-LABEL: share:
; CHECK: xor -128
; CHECK-NEXT: ld d, a
; CHECK-NEXT: or e
; CHECK-NOT: xor -128
; CHECK: ld (hl), d
define void @share(i16 %x, i1 %store, ptr %p) nounwind {
  %cmp = icmp eq i16 %x, -32768
  store volatile i1 %cmp, ptr %p
  br i1 %store, label %save, label %exit
save:
  %flip = xor i16 %x, -32768
  store volatile i16 %flip, ptr %p
  br label %exit
exit:
  ret void
}
