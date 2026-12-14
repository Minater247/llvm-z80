; RUN: llc -mattr=+alternate-regs -verify-machineinstrs %s -o - | FileCheck %s
target triple = "z80"

declare cc211 inreg i16 @next(i16 inreg, i16 inreg) "z80-bank-layout"="de,bc"

; CHECK-LABEL: forward:
; CHECK-NOT: call
; CHECK: jp next
define cc211 inreg i16 @forward(i16 inreg %state, i16 inreg %address) optsize "z80-bank-layout"="de,bc" {
  %v = tail call cc211 inreg i16 @next(i16 inreg %state, i16 inreg %address)
  ret i16 %v
}

; CHECK-LABEL: different:
; CHECK: call next
; CHECK: ret
define cc211 inreg i16 @different(i16 inreg %state, i16 inreg %address) optsize "z80-bank-layout"="hl,bc" {
  %v = tail call cc211 inreg i16 @next(i16 inreg %state, i16 inreg %address)
  ret i16 %v
}

; CHECK-LABEL: primary:
; CHECK: call next
; CHECK: ret
define i16 @primary(i16 %state, i16 %address) optsize {
  %v = tail call cc211 inreg i16 @next(i16 inreg %state, i16 inreg %address)
  ret i16 %v
}
