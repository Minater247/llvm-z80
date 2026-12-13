; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s

target triple = "z80"

define i8 @forward() {
; CHECK-LABEL: forward:
; CHECK: ld hl, (2047)
; CHECK: ld a, h
; CHECK: sub l
  %lo = load i8, ptr inttoptr (i16 2047 to ptr)
  %hi = load i8, ptr inttoptr (i16 2048 to ptr)
  %diff = sub i8 %hi, %lo
  ret i8 %diff
}

define i8 @reverse() {
; CHECK-LABEL: reverse:
; CHECK: ld hl, (32767)
; CHECK: ld a, l
; CHECK: cp h
  %hi = load i8, ptr inttoptr (i16 -32768 to ptr)
  %lo = load i8, ptr inttoptr (i16 32767 to ptr)
  %different = icmp ne i8 %lo, %hi
  %ret = select i1 %different, i8 %hi, i8 5
  ret i8 %ret
}

define i8 @device() {
; CHECK-LABEL: device:
; CHECK: ld a, (801)
; CHECK: ld a, (800)
  %hi = load volatile i8, ptr inttoptr (i16 801 to ptr)
  %lo = load i8, ptr inttoptr (i16 800 to ptr)
  %pair = xor i8 %hi, %lo
  ret i8 %pair
}

define i8 @atomic_byte() {
; CHECK-LABEL: atomic_byte:
; CHECK: ld a, (800)
; CHECK: ld a, (801)
  %lo = load i8, ptr inttoptr (i16 800 to ptr)
  %hi = load atomic i8, ptr inttoptr (i16 801 to ptr) unordered, align 1
  %pair = xor i8 %hi, %lo
  ret i8 %pair
}

define i8 @gap() {
; CHECK-LABEL: gap:
; CHECK: ld a, (800)
; CHECK: ld a, (802)
  %lo = load i8, ptr inttoptr (i16 800 to ptr)
  %hi = load i8, ptr inttoptr (i16 802 to ptr)
  %pair = xor i8 %hi, %lo
  ret i8 %pair
}

define i8 @separated() {
; CHECK-LABEL: separated:
; CHECK: ld a, (800)
; CHECK: ld a, (801)
  %lo = load i8, ptr inttoptr (i16 800 to ptr)
  call void asm sideeffect "", "~{memory}"()
  %hi = load i8, ptr inttoptr (i16 801 to ptr)
  %pair = xor i8 %hi, %lo
  ret i8 %pair
}
