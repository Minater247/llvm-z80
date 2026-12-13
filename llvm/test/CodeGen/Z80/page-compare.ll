; RUN: llc -mtriple=z80 -verify-machineinstrs < %s | FileCheck %s

declare void @use()

define void @fits_byte(i16 %x) minsize optsize {
; CHECK-LABEL: fits_byte:
; CHECK:      ld a, d
; CHECK-NEXT: or a
; CHECK-NEXT: call z, use
  %ok = icmp ult i16 %x, 256
  br i1 %ok, label %do, label %exit
do:
  call void @use()
  br label %exit
exit:
  ret void
}

define void @above_page(i16 %x) minsize optsize {
; CHECK-LABEL: above_page:
; CHECK:      ld a, d
; CHECK-NEXT: cp 17
; CHECK-NEXT: call nc, use
  %ok = icmp uge i16 %x, 4352
  br i1 %ok, label %do, label %exit
do:
  call void @use()
  br label %exit
exit:
  ret void
}

define void @inclusive_limit(i16 %x) minsize optsize {
; CHECK-LABEL: inclusive_limit:
; CHECK:      ld a, d
; CHECK-NEXT: cp 4
; CHECK-NEXT: call c, use
  %ok = icmp ule i16 %x, 1023
  br i1 %ok, label %do, label %exit
do:
  call void @use()
  br label %exit
exit:
  ret void
}

define void @partial_page(i16 %x) minsize optsize {
; CHECK-LABEL: partial_page:
; CHECK: ld de, 257
; CHECK: sbc hl, de
  %ok = icmp ult i16 %x, 257
  br i1 %ok, label %do, label %exit
do:
  call void @use()
  br label %exit
exit:
  ret void
}
