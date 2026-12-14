; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s

; CHECK-LABEL: send_bits:
; CHECK: rrca
; CHECK: ld (hl), a
; CHECK-NEXT: rrca
; CHECK-NEXT: ld (hl), a
; CHECK-NEXT: rrca
; CHECK-NEXT: ld (hl), a
; CHECK-NEXT: rrca
; CHECK-NEXT: ld (hl), a
; CHECK-NEXT: rrca
; CHECK-NEXT: ld (hl), a
; CHECK: ret

; CHECK-LABEL: rotate_both:
; CHECK: rlca
; CHECK: ld (4096), a
; CHECK-NEXT: rlc d
; CHECK-NEXT: rlc d
; CHECK-NEXT: ld a, d
; CHECK-NEXT: ret

target triple = "z80"
declare i8 @llvm.fshl.i8(i8, i8, i8)
declare i8 @llvm.fshr.i8(i8, i8, i8)

define void @send_bits(i8 %x) minsize optsize {
  %a = call i8 @llvm.fshl.i8(i8 %x, i8 %x, i8 7)
  store volatile i8 %a, ptr inttoptr (i16 4096 to ptr)
  %b = call i8 @llvm.fshl.i8(i8 %x, i8 %x, i8 6)
  store volatile i8 %b, ptr inttoptr (i16 4096 to ptr)
  %c = call i8 @llvm.fshr.i8(i8 %x, i8 %x, i8 3)
  store volatile i8 %c, ptr inttoptr (i16 4096 to ptr)
  %d = call i8 @llvm.fshl.i8(i8 %x, i8 %x, i8 4)
  store volatile i8 %d, ptr inttoptr (i16 4096 to ptr)
  %e = call i8 @llvm.fshl.i8(i8 %x, i8 %x, i8 3)
  store volatile i8 %e, ptr inttoptr (i16 4096 to ptr)
  ret void
}

define i8 @rotate_both(i8 %x, i8 %y) minsize optsize nounwind {
  %a = call i8 @llvm.fshl.i8(i8 %x, i8 %x, i8 1)
  store volatile i8 %a, ptr inttoptr (i16 4096 to ptr)
  %b = call i8 @llvm.fshl.i8(i8 %y, i8 %y, i8 2)
  ret i8 %b
}
