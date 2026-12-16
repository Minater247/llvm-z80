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

; CHECK-LABEL: dynamic:
; CHECK: xor d
; CHECK-NEXT: ld d, a
; CHECK-NEXT: or e
; CHECK-NOT: xor
; CHECK: ld (hl), d
define void @dynamic(i16 %x, i8 %page, i1 %store, ptr %p) nounwind {
  %wide = zext i8 %page to i16
  %mask = shl i16 %wide, 8
  %cmp = icmp ne i16 %x, %mask
  store volatile i1 %cmp, ptr %p
  br i1 %store, label %save, label %exit
save:
  %flip = xor i16 %mask, %x
  store volatile i16 %flip, ptr %p
  br label %exit
exit:
  ret void
}
