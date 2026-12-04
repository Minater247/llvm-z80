; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs %s -o - | FileCheck %s

define i24 @negate(i24 %x) optsize {
; CHECK-LABEL: negate:
; CHECK-NOT: _ineg
; CHECK: sbc hl,
; CHECK: ret
  %neg = sub i24 0, %x
  ret i24 %neg
}
