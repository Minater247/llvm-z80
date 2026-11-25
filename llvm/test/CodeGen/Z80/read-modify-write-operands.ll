; RUN: llc -O2 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -O2 -stop-after=z80-prelegalizer-combiner %s -o - | FileCheck %s --check-prefix=EARLY
; RUN: %python %S/Inputs/read-modify-write-operands.py llc %s
;
; Commutative operations retain their read/modify/write address for the ALU
; memory operand. Both source operand orders have the same placement.
target triple = "z80"
declare i8 @llvm.sadd.sat.i8(i8, i8)

; CHECK-LABEL: add:
; CHECK: ld a, (de)
; CHECK-NEXT: add a, (hl)
; CHECK: ld (hl), a
define void @add(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = add i8 %s, %d
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: add_reverse:
; CHECK: ld a, (de)
; CHECK-NEXT: add a, (hl)
; CHECK: ld (hl), a
define void @add_reverse(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = add i8 %d, %s
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: and:
; CHECK: ld a, (de)
; CHECK-NEXT: and (hl)
; CHECK: ld (hl), a
define void @and(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = and i8 %s, %d
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: and_reverse:
; CHECK: ld a, (de)
; CHECK-NEXT: and (hl)
; CHECK: ld (hl), a
define void @and_reverse(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = and i8 %d, %s
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: or:
; CHECK: ld a, (de)
; CHECK-NEXT: or (hl)
; CHECK: ld (hl), a
define void @or(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = or i8 %s, %d
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: or_reverse:
; CHECK: ld a, (de)
; CHECK-NEXT: or (hl)
; CHECK: ld (hl), a
define void @or_reverse(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = or i8 %d, %s
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: xor:
; CHECK: ld a, (de)
; CHECK-NEXT: xor (hl)
; CHECK: ld (hl), a
define void @xor(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = xor i8 %s, %d
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: xor_reverse:
; CHECK: ld a, (de)
; CHECK-NEXT: xor (hl)
; CHECK: ld (hl), a
define void @xor_reverse(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = xor i8 %d, %s
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: sat:
; CHECK: ld a, (de)
; CHECK-NEXT: add a, (hl)
; CHECK: ld (hl), a
define void @sat(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = call i8 @llvm.sadd.sat.i8(i8 %s, i8 %d)
  store i8 %result, ptr %dest
  ret void
}

; CHECK-LABEL: sat_reverse:
; CHECK: ld a, (de)
; CHECK-NEXT: add a, (hl)
; CHECK: ld (hl), a
define void @sat_reverse(ptr %source, ptr %dest) {
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = call i8 @llvm.sadd.sat.i8(i8  %d, i8 %s)
  store i8 %result, ptr %dest
  ret void
}

; Page facts remain available before instruction selection lowers the address
; expressions. Calls make preserving a runtime page more expensive.
declare void @opaque()
; EARLY-LABEL: name: fixed_page
; EARLY: [[S:%[0-9]+]]:_(s8) = G_LOAD
; EARLY-NEXT: [[D:%[0-9]+]]:_(s8) = G_LOAD
; EARLY-NEXT: {{%[0-9]+}}:_(s8) = G_ADD [[S]], [[D]]
define void @fixed_page(ptr %source, i8 %offset) {
  call void @opaque()
  %lo = zext i8 %offset to i16
  %address = or i16 %lo, 12544
  %dest = inttoptr i16 %address to ptr
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = add i8 %d, %s
  store i8 %result, ptr %dest
  ret void
}

; EARLY-LABEL: name: dynamic_page
; EARLY: [[S:%[0-9]+]]:_(s8) = G_LOAD
; EARLY-NEXT: [[D:%[0-9]+]]:_(s8) = G_LOAD
; EARLY-NEXT: {{%[0-9]+}}:_(s8) = G_ADD [[D]], [[S]]
define void @dynamic_page(ptr %source, ptr %dest) {
  call void @opaque()
  %s = load i8, ptr %source
  %d = load i8, ptr %dest
  %result = add i8 %d, %s
  store i8 %result, ptr %dest
  ret void
}
