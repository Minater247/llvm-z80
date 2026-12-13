; RUN: llc -verify-machineinstrs < %s | FileCheck %s

; Both addresses are already complete in the incoming pairs.
; CHECK-LABEL: repeat_address:
; CHECK-NOT: ld
; CHECK: ld a, (de)
; CHECK-NEXT: ld (bc), a
; CHECK-NEXT: dec l
; CHECK-NEXT: jr nz
; CHECK: ret

target triple = "z80"

define void @repeat_address(i16 range(i16 16384, 16640) %a, i16 range(i16 16384, 16640) %b, i8 %x) minsize optsize nounwind {
entry:
  %src = inttoptr i16 %a to ptr
  %dst = inttoptr i16 %b to ptr
  br label %loop
loop:
  %n = phi i8 [ %x, %entry ], [ %next, %loop ]
  %value = load volatile i8, ptr %src
  store volatile i8 %value, ptr %dst
  %next = add i8 %n, -1
  %more = icmp ne i8 %next, 0
  br i1 %more, label %loop, label %end
end:
  ret void
}

define void @repeated_store(i16 range(i16 8192, 8224) %a, i8 %x) minsize optsize nounwind {
; CHECK-LABEL: repeated_store:
; CHECK: ld l, e
; CHECK-NEXT: ld h, d
; CHECK: ld (hl), c
; CHECK: ld (hl), a
; CHECK: ld (hl), a
; CHECK: ret
  %dst = inttoptr i16 %a to ptr
  store volatile i8 %x, ptr %dst
  %next = add i8 %x, 1
  store volatile i8 %next, ptr %dst
  %last = add i8 %x, 2
  store volatile i8 %last, ptr %dst
  ret void
}

define i8 @mixed(i16 range(i16 8192, 8224) %a) minsize optsize nounwind {
  %dst = inttoptr i16 %a to ptr
; CHECK-LABEL: mixed:
; CHECK: ld d, 32
; CHECK: xor d
; CHECK: ret
  %v = load volatile i8, ptr %dst
  %h = lshr i16 %a, 8
  %high = trunc i16 %h to i8
  %result = xor i8 %v, %high
  ret i8 %result
}
