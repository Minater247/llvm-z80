; RUN: llc -verify-machineinstrs -stop-after=finalize-isel %s -o - | FileCheck %s
; RUN: llc -verify-machineinstrs %s -o %t.s
; RUN: %python %S/Inputs/conditional-byte-update.py %t.s
; RUN: llc -regalloc=greedy -mattr=+alternate-regs -verify-machineinstrs %s -o %t.bank.s
; RUN: %python %S/Inputs/conditional-byte-update.py %t.bank.s
target triple = "z80"

; CHECK-LABEL: name: set
; CHECK: BIT8gb
; CHECK-NEXT: JQCC %bb.{{[0-9]+}}, 1
; CHECK: OR8ai -16
; CHECK: PHI
define i8 @set(i8 %x) minsize optsize {
  %base = and i8 %x, 7
  %bit = and i8 %x, 8
  %test = icmp eq i8 %bit, 0
  %changed = or i8 %base, -16
  %r = select i1 %test, i8 %base, i8 %changed
  ret i8 %r
}

; CHECK-LABEL: name: invert
; CHECK: BIT8gb
; CHECK-NEXT: JQCC %bb.{{[0-9]+}}, 0
; CHECK: XOR8ai 5
; CHECK: PHI
define i8 @invert(i8 %x) minsize optsize {
  %base = and i8 %x, 7
  %bit = and i8 %x, 8
  %test = icmp eq i8 %bit, 0
  %changed = xor i8 %base, 5
  %r = select i1 %test, i8 %changed, i8 %base
  ret i8 %r
}

; CHECK-LABEL: name: shared
; CHECK: OR8ai -16
; CHECK: BIT8gb
; CHECK-NEXT: JQCC %bb.{{[0-9]+}}, 1
; CHECK: PHI
define i8 @shared(i8 %x) minsize optsize {
  %base = and i8 %x, 7
  %bit = and i8 %x, 8
  %test = icmp eq i8 %bit, 0
  %changed = or i8 %base, -16
  %r = select i1 %test, i8 %base, i8 %changed
  %v = add i8 %r, %changed
  ret i8 %v
}
