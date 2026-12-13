; RUN: llc -mattr=+whole-program-interrupt-abi,-alternate-regs -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=MEMORY --implicit-check-not=exx
; MEMORY-LABEL: device:
; MEMORY: ld {{[a-z]+}}, (head)
; MEMORY: ld (head),
;
; RUN: llc -mattr=+alternate-regs,+whole-program-interrupt-abi -stop-before=z80-branch-select %s -o %t.mir
; RUN: FileCheck %s --check-prefix=FRAME < %t.mir
; RUN: llc -mattr=+alternate-regs,+whole-program-interrupt-abi -start-before=z80-branch-select -verify-machineinstrs %t.mir -o %t.resume.s
; RUN: FileCheck %s < %t.resume.s
; RUN: FileCheck %s --check-prefix=MAIN < %t.resume.s
; FRAME-LABEL: name: {{ *}}handler
; FRAME: stackSize: {{ *}}0
; FRAME: offset: -4, size: 2
; FRAME-NEXT: stack-id: noalloc, callee-saved-register: '$hl_alt'
; FRAME: offset: -6, size: 2
; FRAME-NEXT: stack-id: noalloc, callee-saved-register: '$af'
; FRAME: offset: -8, size: 2
; FRAME-NEXT: stack-id: noalloc, callee-saved-register: '$hl'
; FRAME-NOT: callee-saved-register:
; FRAME: body:
;
; RUN: llc -mattr=+alternate-regs,+whole-program-interrupt-abi -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: FileCheck %s --check-prefix=MAIN < %t.s
; RUN: %python %S/Inputs/interrupt-state.py llc %s %t.s
;
; A foreground transmitter and its interrupt handler consume a private ring.
; The polling loop must leave the primary bank selected while waiting.
; CHECK-LABEL: handler:
; CHECK-NOT: (head)
; CHECK: call switch
; CHECK-NOT: (head)
; CHECK: reti
; MAIN-LABEL: main:
; MAIN: ld bc, (head)
; MAIN-NEXT: exx
; MAIN-NEXT: ei
; CHECK-LABEL: device:
; CHECK: di
; CHECK-NEXT: exx
; CHECK-NOT: (head)
; CHECK: inc c
; CHECK-NEXT: ei
; CHECK-LABEL: poll:
; CHECK-NOT: exx
; CHECK: ld a, (13440)
; CHECK-NEXT: rrca
; CHECK-NEXT: jr nc
; CHECK: di
; CHECK-NEXT: exx
; CHECK-NOT: (head)
; CHECK: inc c
; CHECK-NEXT: ei
target triple = "z80"
@head = internal global i16 21760, align 1

define internal fastcc void @device() minsize optsize nounwind {
  call void asm sideeffect "di", "~{memory}"()
  store volatile i8 2, ptr inttoptr (i16 13440 to ptr)
  %control = load i8, ptr inttoptr (i16 19500 to ptr)
  store volatile i8 %control, ptr inttoptr (i16 13441 to ptr)
  store volatile i8 3, ptr inttoptr (i16 13440 to ptr)
  %cursor = load i16, ptr @head, align 1
  %p = inttoptr i16 %cursor to ptr
  %sample = load i8, ptr %p
  store volatile i8 %sample, ptr inttoptr (i16 13441 to ptr)
  %hi = and i16 %cursor, -256
  %inc = add i16 %cursor, 1
  %lo = and i16 %inc, 255
  %next = or i16 %hi, %lo
  store i16 %next, ptr @head, align 1
  call void asm sideeffect "ei", "~{memory}"()
  ret void
}

define internal fastcc void @poll() minsize optsize nounwind {
entry:
  br label %wait
wait:
  %status = load volatile i8, ptr inttoptr (i16 13440 to ptr)
  %bit = and i8 %status, 1
  %ready = icmp ne i8 %bit, 0
  br i1 %ready, label %write, label %wait
write:
  call fastcc void @device()
  ret void
}

define internal fastcc void @event() minsize optsize nounwind {
  store volatile i8 2, ptr inttoptr (i16 13440 to ptr)
  %control = load i8, ptr inttoptr (i16 19500 to ptr)
  store volatile i8 %control, ptr inttoptr (i16 13441 to ptr)
  store volatile i8 3, ptr inttoptr (i16 13440 to ptr)
  store volatile i8 0, ptr inttoptr (i16 1234 to ptr)
  store volatile i8 1, ptr inttoptr (i16 1234 to ptr)
  store volatile i8 2, ptr inttoptr (i16 1234 to ptr)
  store volatile i8 3, ptr inttoptr (i16 1234 to ptr)
  %cursor = load i16, ptr @head, align 1
  %p = inttoptr i16 %cursor to ptr
  %sample = load i8, ptr %p
  store volatile i8 %sample, ptr inttoptr (i16 13441 to ptr)
  %hi = and i16 %cursor, -256
  %inc = add i16 %cursor, 1
  %lo = and i16 %inc, 255
  %next = or i16 %hi, %lo
  store i16 %next, ptr @head, align 1
  ret void
}

define internal fastcc void @switch() minsize optsize nounwind noinline {
  store volatile i8 7, ptr inttoptr (i16 8721 to ptr)
  call void asm sideeffect "", "~{memory}"()
  ret void
}

define void @handler() minsize optsize nounwind "interrupt"="Generic" {
  call fastcc void @event()
  call fastcc void @switch()
  call fastcc void @event()
  call fastcc void @event()
  call fastcc void @event()
  call fastcc void @event()
  ret void
}

define void @main() minsize optsize nounwind noreturn {
  call void asm sideeffect "ei", "~{memory}"()
  br label %loop
loop:
  call fastcc void @device()
  call fastcc void @poll()
  call fastcc void @device()
  call fastcc void @poll()
  call fastcc void @device()
  call fastcc void @poll()
  call fastcc void @device()
  call fastcc void @poll()
  br label %loop
}
