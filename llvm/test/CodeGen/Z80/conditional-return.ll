; RUN: llc -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/conditional-return.py %t.s

; CHECK-LABEL: maybe_store:
; CHECK: or a
; CHECK-NEXT: ret z
; CHECK: ld (512), a
; CHECK: ret

target triple = "z80"

define void @maybe_store(i8 %test) {
  %skip = icmp eq i8 %test, 0
  br i1 %skip, label %done, label %write
write:
  store volatile i8 9, ptr inttoptr(i16 512 to ptr)
  br label %done
done:
  ret void
}
