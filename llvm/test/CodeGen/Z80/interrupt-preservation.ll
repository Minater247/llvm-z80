; RUN: llc -O2 -mattr=+alternate-regs -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -O2 -mtriple=ez80 -mattr=+alternate-regs -verify-machineinstrs %s -o %t.ez80.s
; RUN: llc -O2 -mtriple=ez80 -mattr=+alternate-regs -verify-machineinstrs -filetype=obj %s -o %t.ez80.o
; RUN: llc -mtriple=ez80 -mattr=+alternate-regs -verify-machineinstrs -stop-before=z80-branch-select %s -o %t.mir
; RUN: FileCheck %s --check-prefix=ADL < %t.mir
; RUN: llc -mtriple=ez80 -mattr=+alternate-regs -verify-machineinstrs -start-before=z80-branch-select %t.mir -o %t.resume.s
; RUN: %python %S/Inputs/interrupt-preservation.py llc %s %t.dir

target triple = "z80"
declare void @work(ptr)

; In ADL mode each push occupies three bytes below the three-byte return PC.
; ADL-LABEL: name: {{ *}}leaf_irq
; ADL: stackSize: {{ *}}0
; ADL: offset: -6, size: 3
; ADL-NEXT: stack-id: noalloc, callee-saved-register: '$af'
; ADL: offset: -9, size: 3
; ADL-NEXT: stack-id: noalloc, callee-saved-register: '$ude'
; ADL: offset: -12, size: 3
; ADL-NEXT: stack-id: noalloc, callee-saved-register: '$uhl'
; ADL: EI
; ADL-NEXT: RETI24 implicit-def $spl, implicit $spl
; CHECK-LABEL: leaf_irq:
; CHECK: push af
; CHECK: push hl
; CHECK: pop hl
; CHECK: pop af
; CHECK-NEXT: ei
; CHECK-NEXT: reti
define void @leaf_irq() nounwind "interrupt"="Generic" {
  %old = load volatile i16, ptr inttoptr (i16 20480 to ptr)
  %new = add i16 %old, 1
  store volatile i16 %new, ptr inttoptr (i16 20480 to ptr)
  ret void
}

; A tail-call hint must retain the interrupt epilogue and reenable sequence.
; CHECK-LABEL: call_irq:
; CHECK: ex af, af'
; CHECK-NEXT: push af
; CHECK-NEXT: ex af, af'
; CHECK: exx
; CHECK: call work
; CHECK: ei
; CHECK-NEXT: reti
define void @call_irq() nounwind "interrupt"="Generic" {
  tail call void @work(ptr inttoptr (i16 20482 to ptr))
  ret void
}

; CHECK-LABEL: nmi_handler:
; CHECK-NOT: ei
; CHECK: retn
define void @nmi_handler() nounwind "interrupt"="NMI" {
  %old = load volatile i8, ptr inttoptr (i16 20483 to ptr)
  %new = add i8 %old, 1
  store volatile i8 %new, ptr inttoptr (i16 20483 to ptr)
  ret void
}

; A stack object exercises the frame's extra scratch registers and flags.
define void @frame_irq() nounwind "interrupt"="Generic" {
  %buffer = alloca [12 x i8], align 1
  store volatile i8 17, ptr %buffer
  call void @work(ptr %buffer)
  %value = load volatile i8, ptr %buffer
  store volatile i8 %value, ptr inttoptr (i16 20484 to ptr)
  ret void
}
