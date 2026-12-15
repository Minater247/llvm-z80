; RUN: llc -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/constant-bit-test.py %t.s
; RUN: llc -regalloc=greedy -mattr=+alternate-regs -verify-machineinstrs %s -o %t.bank.s
; RUN: %python %S/Inputs/constant-bit-test.py %t.bank.s
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o /dev/null
target triple = "z80"

; CHECK-LABEL: holes:
; CHECK-NOT: sla
; CHECK: and 3
; CHECK: cp 3
; CHECK: ret
define i8 @holes(i8 %x) minsize optsize {
  %i = and i8 %x, 15
  %idx = zext i8 %i to i16
  %bit = shl i16 1, %idx
  %set = and i16 %bit, 30583
  %test = icmp eq i16 %set, 0
  %v = select i1 %test, i8 9, i8 42
  ret i8 %v
}

; CHECK-LABEL: sparse:
; CHECK-NOT: srl
; CHECK: and 5
; CHECK: ret
define i8 @sparse(i8 %x) minsize optsize {
  %i = and i8 %x, 7
  %shift = lshr i8 10, %i
  %bit = and i8 %shift, 1
  %test = icmp ne i8 %bit, 0
  %v = select i1 %test, i8 9, i8 42
  ret i8 %v
}

; The four set positions vary in all three index bits.
; CHECK-LABEL: irregular:
; CHECK: ld a, 128
; CHECK: rlca
; CHECK-NEXT: djnz
define i8 @irregular(i8 %x) minsize optsize {
  %i = and i8 %x, 7
  %shift = shl i8 1, %i
  %bit = and i8 %shift, 23
  %test = icmp ne i8 %bit, 0
  %v = select i1 %test, i8 9, i8 42
  ret i8 %v
}
