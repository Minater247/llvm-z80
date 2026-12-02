; RUN: llc -mattr=+alternate-regs -stop-after=z80-machine-prera-opt -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mattr=+alternate-regs -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=ASM
;
; The address-argument convention is introduced by private-state promotion.
; A loaded cursor can retain its pair when its page is replaced, just as an
; incoming bank argument can. Ordinary inputs retain byte-copy choices.
target triple = "z80"
@word = global i16 0

define fastcc void @loaded_page(i16 inreg %port) "z80-address-arguments"="16384" {
; CHECK-LABEL: name: loaded_page
; CHECK: BANK_SETH16 {{.*}}, 98
; ASM-LABEL: loaded_page:
; ASM: exx
; ASM: ld {{[bdehl]}}, 98
; ASM: exx
  %old = load i16, ptr @word
  %low = and i16 %old, 255
  %next = or i16 %low, 25088
  %ptr = inttoptr i16 %next to ptr
  %v = load i8, ptr %ptr
  %out = inttoptr i16 %port to ptr
  store volatile i8 %v, ptr %out
  %inc = add i16 %old, 1
  %newlow = and i16 %inc, 255
  %advanced = or i16 %newlow, 25088
  store i16 %advanced, ptr @word
  ret void
}

define i16 @ordinary_input(i16 %old) {
; CHECK-LABEL: name: ordinary_input
; CHECK-NOT: SETH16
; CHECK: RET16
  %low = and i16 %old, 255
  %next = or i16 %low, 25088
  ret i16 %next
}
