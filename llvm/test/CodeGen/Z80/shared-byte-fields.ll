; RUN: llc -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/shared-byte-fields.py %t.s
; RUN: llc -mattr=+alternate-regs -verify-machineinstrs %s -o %t.alt.s
; RUN: %python %S/Inputs/shared-byte-fields.py %t.alt.s
target triple = "z80"

; CHECK-LABEL: halves:
; CHECK-COUNT-4: rrca
; CHECK-NEXT: xor d
; CHECK-NEXT: and 85
; CHECK-NEXT: xor d
; CHECK: ret
define i8 @halves(i8 %x, i8 %y) minsize optsize nounwind {
  %r = lshr i8 %x, 4
  %lo = and i8 %r, 5
  %l = shl i8 %x, 4
  %hi = and i8 %l, 80
  %fields = or disjoint i8 %lo, %hi
  %rest = and i8 %y, 170
  %v = or disjoint i8 %fields, %rest
  ret i8 %v
}

; CHECK-LABEL: blend:
; CHECK-COUNT-3: rlca
; CHECK-NEXT: xor d
; CHECK-NEXT: and 31
; CHECK-NEXT: xor d
; CHECK: ret
define i8 @blend(i8 %x, i8 %y) minsize optsize nounwind {
  %lo = lshr i8 %x, 5
  %l = shl i8 %x, 3
  %hi = and i8 %l, 24
  %fields = or disjoint i8 %lo, %hi
  %rest = and i8 %y, 224
  %v = or disjoint i8 %fields, %rest
  ret i8 %v
}

; CHECK-LABEL: interleaved:
; CHECK-COUNT-4: rrca
; CHECK: and 3
; CHECK-NOT: rrca
; CHECK-NOT: rlca
; CHECK: and -64
; CHECK: ret
define i8 @interleaved(i8 %x, i8 %y) minsize optsize nounwind {
  %r = lshr i8 %x, 4
  %lo = and i8 %r, 3
  %rest = and i8 %y, 60
  %pair = or disjoint i8 %lo, %rest
  %l = shl i8 %x, 4
  %hi = and i8 %l, 192
  %v = or disjoint i8 %pair, %hi
  ret i8 %v
}

define i8 @unmasked(i8 %x, i8 %y) minsize optsize nounwind {
  %lo = lshr i8 %x, 4
  %l = shl i8 %x, 4
  %hi = and i8 %l, 128
  %v = xor i8 %lo, %hi
  ret i8 %v
}
