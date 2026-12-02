; Page-local updates retain the preceding address, including constant pages.
; RUN: llc -stop-after=instruction-select -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -verify-machineinstrs %s -o %t.s
; RUN: %python %S/Inputs/page-cursor-reuse.py %t.s
; RUN: llc -regalloc=greedy -verify-machineinstrs %s -o %t.greedy.s
; RUN: %python %S/Inputs/page-cursor-reuse.py %t.greedy.s
; RUN: llc -mattr=+alternate-regs -verify-machineinstrs %s -o %t.bank.s
; RUN: %python %S/Inputs/page-cursor-reuse.py %t.bank.s
; RUN: llc -regalloc=greedy -mattr=+alternate-regs -verify-machineinstrs %s -o %t.greedy-bank.s
; RUN: %python %S/Inputs/page-cursor-reuse.py %t.greedy-bank.s
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o /dev/null

target triple = "z80"

define void @forward(ptr %source, i8 %start) {
; CHECK-LABEL: name: forward
; CHECK-COUNT-3: INC8r
  %z0 = zext i8 %start to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  %s0 = getelementptr i8, ptr %source, i16 0
  %v0 = load i8, ptr %s0
  store i8 %v0, ptr %d0
  %b1 = add i8 %start, 1
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  %s1 = getelementptr i8, ptr %source, i16 1
  %v1 = load i8, ptr %s1
  store i8 %v1, ptr %d1
  %b2 = add i8 %start, 2
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  %s2 = getelementptr i8, ptr %source, i16 2
  %v2 = load i8, ptr %s2
  store i8 %v2, ptr %d2
  %b3 = add i8 %start, 3
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  %s3 = getelementptr i8, ptr %source, i16 3
  %v3 = load i8, ptr %s3
  store i8 %v3, ptr %d3
  ret void
}

define void @backward(ptr %source, i8 %start) {
; CHECK-LABEL: name: backward
; CHECK-COUNT-3: DEC8r
  %z0 = zext i8 %start to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  %s0 = getelementptr i8, ptr %source, i16 0
  %v0 = load i8, ptr %s0
  store i8 %v0, ptr %d0
  %b1 = add i8 %start, -1
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  %s1 = getelementptr i8, ptr %source, i16 -1
  %v1 = load i8, ptr %s1
  store i8 %v1, ptr %d1
  %b2 = add i8 %start, -2
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  %s2 = getelementptr i8, ptr %source, i16 -2
  %v2 = load i8, ptr %s2
  store i8 %v2, ptr %d2
  %b3 = add i8 %start, -3
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  %s3 = getelementptr i8, ptr %source, i16 -3
  %v3 = load i8, ptr %s3
  store i8 %v3, ptr %d3
  ret void
}

define void @ordered(ptr %source, i8 %start) {
; CHECK-LABEL: name: ordered
; CHECK-COUNT-3: INC8r
  %z0 = zext i8 %start to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  %s0 = getelementptr i8, ptr %source, i16 0
  %v0 = load volatile i8, ptr %s0
  store volatile i8 %v0, ptr %d0
  %b1 = add i8 %start, 1
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  %s1 = getelementptr i8, ptr %source, i16 1
  %v1 = load volatile i8, ptr %s1
  store volatile i8 %v1, ptr %d1
  %b2 = add i8 %start, 2
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  %s2 = getelementptr i8, ptr %source, i16 2
  %v2 = load volatile i8, ptr %s2
  store volatile i8 %v2, ptr %d2
  %b3 = add i8 %start, 3
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  %s3 = getelementptr i8, ptr %source, i16 3
  %v3 = load volatile i8, ptr %s3
  store volatile i8 %v3, ptr %d3
  ret void
}

define void @different_pages(ptr %source, i8 %start) {
; CHECK-LABEL: name: different_pages
  %z0 = zext i8 %start to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  %s0 = getelementptr i8, ptr %source, i16 0
  %v0 = load volatile i8, ptr %s0
  store volatile i8 %v0, ptr %d0
  %b1 = add i8 %start, 1
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12800
  %d1 = inttoptr i16 %a1 to ptr
  %s1 = getelementptr i8, ptr %source, i16 1
  %v1 = load volatile i8, ptr %s1
  store volatile i8 %v1, ptr %d1
  %b2 = add i8 %start, 2
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  %s2 = getelementptr i8, ptr %source, i16 2
  %v2 = load volatile i8, ptr %s2
  store volatile i8 %v2, ptr %d2
  %b3 = add i8 %start, 3
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12800
  %d3 = inttoptr i16 %a3 to ptr
  %s3 = getelementptr i8, ptr %source, i16 3
  %v3 = load volatile i8, ptr %s3
  store volatile i8 %v3, ptr %d3
  ret void
}

; Legalizing masked word arithmetic can create separate equal page constants.
define void @wide_base(ptr %source, i16 %start) {
; CHECK-LABEL: name: wide_base
; CHECK-COUNT-3: INCL16
  %b0 = add i16 %start, 0
  %z0 = and i16 %b0, 255
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  %s0 = getelementptr i8, ptr %source, i16 0
  %v0 = load i8, ptr %s0
  store i8 %v0, ptr %d0
  %b1 = add i16 %start, 1
  %z1 = and i16 %b1, 255
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  %s1 = getelementptr i8, ptr %source, i16 1
  %v1 = load i8, ptr %s1
  store i8 %v1, ptr %d1
  %b2 = add i16 %start, 2
  %z2 = and i16 %b2, 255
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  %s2 = getelementptr i8, ptr %source, i16 2
  %v2 = load i8, ptr %s2
  store i8 %v2, ptr %d2
  %b3 = add i16 %start, 3
  %z3 = and i16 %b3, 255
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  %s3 = getelementptr i8, ptr %source, i16 3
  %v3 = load i8, ptr %s3
  store i8 %v3, ptr %d3
  ret void
}

; A byte published after its address is formed shares the updated low lane.
define void @shared_byte(ptr %source, i8 %start) {
; CHECK-LABEL: name: shared_byte
; CHECK: [[FIRST:%[0-9]+]]:r16 = INSERT_SUBREG
; CHECK: COPY [[FIRST]].sub_low
; CHECK: [[SECOND:%[0-9]+]]:r16 = INSERT_SUBREG [[FIRST]]
; CHECK: COPY [[SECOND]].sub_low
; CHECK: RET16
  %z0 = zext i8 %start to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  %v0 = load volatile i8, ptr %source
  store volatile i8 %v0, ptr %d0
  %b1 = add i8 %start, 1
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  store volatile i8 %b1, ptr %source
  %v1 = load volatile i8, ptr %source
  store volatile i8 %v1, ptr %d1
  %b2 = add i8 %start, 2
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  store volatile i8 %b2, ptr %source
  %v2 = load volatile i8, ptr %source
  store volatile i8 %v2, ptr %d2
  ret void
}

define void @fill_zero(ptr %unused, i8 %start) {
; CHECK-LABEL: name: fill_zero
  %b0 = add i8 %start, 0
  %z0 = zext i8 %b0 to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  store volatile i8 0, ptr %d0
  %b1 = add i8 %start, 1
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  store volatile i8 0, ptr %d1
  %b2 = add i8 %start, 2
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  store volatile i8 0, ptr %d2
  %b3 = add i8 %start, 3
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  store volatile i8 0, ptr %d3
  %b4 = add i8 %start, 4
  %z4 = zext i8 %b4 to i16
  %a4 = or i16 %z4, 12544
  %d4 = inttoptr i16 %a4 to ptr
  store volatile i8 0, ptr %d4
  %b5 = add i8 %start, 5
  %z5 = zext i8 %b5 to i16
  %a5 = or i16 %z5, 12544
  %d5 = inttoptr i16 %a5 to ptr
  store volatile i8 0, ptr %d5
  %b6 = add i8 %start, 6
  %z6 = zext i8 %b6 to i16
  %a6 = or i16 %z6, 12544
  %d6 = inttoptr i16 %a6 to ptr
  store volatile i8 0, ptr %d6
  %b7 = add i8 %start, 7
  %z7 = zext i8 %b7 to i16
  %a7 = or i16 %z7, 12544
  %d7 = inttoptr i16 %a7 to ptr
  store volatile i8 0, ptr %d7
  ret void
}

define void @fill_value(ptr %unused, i8 %start) {
; CHECK-LABEL: name: fill_value
  %b0 = add i8 %start, 0
  %z0 = zext i8 %b0 to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  store volatile i8 173, ptr %d0
  %b1 = add i8 %start, 1
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  store volatile i8 173, ptr %d1
  %b2 = add i8 %start, 2
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  store volatile i8 173, ptr %d2
  %b3 = add i8 %start, 3
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  store volatile i8 173, ptr %d3
  %b4 = add i8 %start, 4
  %z4 = zext i8 %b4 to i16
  %a4 = or i16 %z4, 12544
  %d4 = inttoptr i16 %a4 to ptr
  store volatile i8 173, ptr %d4
  %b5 = add i8 %start, 5
  %z5 = zext i8 %b5 to i16
  %a5 = or i16 %z5, 12544
  %d5 = inttoptr i16 %a5 to ptr
  store volatile i8 173, ptr %d5
  %b6 = add i8 %start, 6
  %z6 = zext i8 %b6 to i16
  %a6 = or i16 %z6, 12544
  %d6 = inttoptr i16 %a6 to ptr
  store volatile i8 173, ptr %d6
  %b7 = add i8 %start, 7
  %z7 = zext i8 %b7 to i16
  %a7 = or i16 %z7, 12544
  %d7 = inttoptr i16 %a7 to ptr
  store volatile i8 173, ptr %d7
  ret void
}

; Reuse follows the adjacent address, independently of the offset sign.
define void @positive_backward(ptr %source, i8 %start) {
; CHECK-LABEL: name: positive_backward
; CHECK-COUNT-3: DEC8r
  %b0 = add i8 %start, 5
  %z0 = zext i8 %b0 to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  %s0 = getelementptr i8, ptr %source, i16 0
  %v0 = load volatile i8, ptr %s0
  store volatile i8 %v0, ptr %d0
  %b1 = add i8 %start, 4
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  %s1 = getelementptr i8, ptr %source, i16 -1
  %v1 = load volatile i8, ptr %s1
  store volatile i8 %v1, ptr %d1
  %b2 = add i8 %start, 3
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  %s2 = getelementptr i8, ptr %source, i16 -2
  %v2 = load volatile i8, ptr %s2
  store volatile i8 %v2, ptr %d2
  %b3 = add i8 %start, 2
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  %s3 = getelementptr i8, ptr %source, i16 -3
  %v3 = load volatile i8, ptr %s3
  store volatile i8 %v3, ptr %d3
  ret void
}

; Reuse follows the adjacent address, independently of the offset sign.
define void @negative_forward(ptr %source, i8 %start) {
; CHECK-LABEL: name: negative_forward
; CHECK-COUNT-3: INC8r
  %b0 = add i8 %start, -5
  %z0 = zext i8 %b0 to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  %s0 = getelementptr i8, ptr %source, i16 0
  %v0 = load volatile i8, ptr %s0
  store volatile i8 %v0, ptr %d0
  %b1 = add i8 %start, -4
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  %s1 = getelementptr i8, ptr %source, i16 1
  %v1 = load volatile i8, ptr %s1
  store volatile i8 %v1, ptr %d1
  %b2 = add i8 %start, -3
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  %s2 = getelementptr i8, ptr %source, i16 2
  %v2 = load volatile i8, ptr %s2
  store volatile i8 %v2, ptr %d2
  %b3 = add i8 %start, -2
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  %s3 = getelementptr i8, ptr %source, i16 3
  %v3 = load volatile i8, ptr %s3
  store volatile i8 %v3, ptr %d3
  ret void
}

; Recognize an entire bounded chain, including offsets beyond sixteen.
define void @fill_long(ptr %unused, i8 %start) {
; CHECK-LABEL: name: fill_long
; CHECK: REG_SEQUENCE
; CHECK-COUNT-31: INSERT_SUBREG
; CHECK: RET16
  %b0 = add i8 %start, 0
  %z0 = zext i8 %b0 to i16
  %a0 = or i16 %z0, 12544
  %d0 = inttoptr i16 %a0 to ptr
  store volatile i8 173, ptr %d0
  %b1 = add i8 %start, 1
  %z1 = zext i8 %b1 to i16
  %a1 = or i16 %z1, 12544
  %d1 = inttoptr i16 %a1 to ptr
  store volatile i8 173, ptr %d1
  %b2 = add i8 %start, 2
  %z2 = zext i8 %b2 to i16
  %a2 = or i16 %z2, 12544
  %d2 = inttoptr i16 %a2 to ptr
  store volatile i8 173, ptr %d2
  %b3 = add i8 %start, 3
  %z3 = zext i8 %b3 to i16
  %a3 = or i16 %z3, 12544
  %d3 = inttoptr i16 %a3 to ptr
  store volatile i8 173, ptr %d3
  %b4 = add i8 %start, 4
  %z4 = zext i8 %b4 to i16
  %a4 = or i16 %z4, 12544
  %d4 = inttoptr i16 %a4 to ptr
  store volatile i8 173, ptr %d4
  %b5 = add i8 %start, 5
  %z5 = zext i8 %b5 to i16
  %a5 = or i16 %z5, 12544
  %d5 = inttoptr i16 %a5 to ptr
  store volatile i8 173, ptr %d5
  %b6 = add i8 %start, 6
  %z6 = zext i8 %b6 to i16
  %a6 = or i16 %z6, 12544
  %d6 = inttoptr i16 %a6 to ptr
  store volatile i8 173, ptr %d6
  %b7 = add i8 %start, 7
  %z7 = zext i8 %b7 to i16
  %a7 = or i16 %z7, 12544
  %d7 = inttoptr i16 %a7 to ptr
  store volatile i8 173, ptr %d7
  %b8 = add i8 %start, 8
  %z8 = zext i8 %b8 to i16
  %a8 = or i16 %z8, 12544
  %d8 = inttoptr i16 %a8 to ptr
  store volatile i8 173, ptr %d8
  %b9 = add i8 %start, 9
  %z9 = zext i8 %b9 to i16
  %a9 = or i16 %z9, 12544
  %d9 = inttoptr i16 %a9 to ptr
  store volatile i8 173, ptr %d9
  %b10 = add i8 %start, 10
  %z10 = zext i8 %b10 to i16
  %a10 = or i16 %z10, 12544
  %d10 = inttoptr i16 %a10 to ptr
  store volatile i8 173, ptr %d10
  %b11 = add i8 %start, 11
  %z11 = zext i8 %b11 to i16
  %a11 = or i16 %z11, 12544
  %d11 = inttoptr i16 %a11 to ptr
  store volatile i8 173, ptr %d11
  %b12 = add i8 %start, 12
  %z12 = zext i8 %b12 to i16
  %a12 = or i16 %z12, 12544
  %d12 = inttoptr i16 %a12 to ptr
  store volatile i8 173, ptr %d12
  %b13 = add i8 %start, 13
  %z13 = zext i8 %b13 to i16
  %a13 = or i16 %z13, 12544
  %d13 = inttoptr i16 %a13 to ptr
  store volatile i8 173, ptr %d13
  %b14 = add i8 %start, 14
  %z14 = zext i8 %b14 to i16
  %a14 = or i16 %z14, 12544
  %d14 = inttoptr i16 %a14 to ptr
  store volatile i8 173, ptr %d14
  %b15 = add i8 %start, 15
  %z15 = zext i8 %b15 to i16
  %a15 = or i16 %z15, 12544
  %d15 = inttoptr i16 %a15 to ptr
  store volatile i8 173, ptr %d15
  %b16 = add i8 %start, 16
  %z16 = zext i8 %b16 to i16
  %a16 = or i16 %z16, 12544
  %d16 = inttoptr i16 %a16 to ptr
  store volatile i8 173, ptr %d16
  %b17 = add i8 %start, 17
  %z17 = zext i8 %b17 to i16
  %a17 = or i16 %z17, 12544
  %d17 = inttoptr i16 %a17 to ptr
  store volatile i8 173, ptr %d17
  %b18 = add i8 %start, 18
  %z18 = zext i8 %b18 to i16
  %a18 = or i16 %z18, 12544
  %d18 = inttoptr i16 %a18 to ptr
  store volatile i8 173, ptr %d18
  %b19 = add i8 %start, 19
  %z19 = zext i8 %b19 to i16
  %a19 = or i16 %z19, 12544
  %d19 = inttoptr i16 %a19 to ptr
  store volatile i8 173, ptr %d19
  %b20 = add i8 %start, 20
  %z20 = zext i8 %b20 to i16
  %a20 = or i16 %z20, 12544
  %d20 = inttoptr i16 %a20 to ptr
  store volatile i8 173, ptr %d20
  %b21 = add i8 %start, 21
  %z21 = zext i8 %b21 to i16
  %a21 = or i16 %z21, 12544
  %d21 = inttoptr i16 %a21 to ptr
  store volatile i8 173, ptr %d21
  %b22 = add i8 %start, 22
  %z22 = zext i8 %b22 to i16
  %a22 = or i16 %z22, 12544
  %d22 = inttoptr i16 %a22 to ptr
  store volatile i8 173, ptr %d22
  %b23 = add i8 %start, 23
  %z23 = zext i8 %b23 to i16
  %a23 = or i16 %z23, 12544
  %d23 = inttoptr i16 %a23 to ptr
  store volatile i8 173, ptr %d23
  %b24 = add i8 %start, 24
  %z24 = zext i8 %b24 to i16
  %a24 = or i16 %z24, 12544
  %d24 = inttoptr i16 %a24 to ptr
  store volatile i8 173, ptr %d24
  %b25 = add i8 %start, 25
  %z25 = zext i8 %b25 to i16
  %a25 = or i16 %z25, 12544
  %d25 = inttoptr i16 %a25 to ptr
  store volatile i8 173, ptr %d25
  %b26 = add i8 %start, 26
  %z26 = zext i8 %b26 to i16
  %a26 = or i16 %z26, 12544
  %d26 = inttoptr i16 %a26 to ptr
  store volatile i8 173, ptr %d26
  %b27 = add i8 %start, 27
  %z27 = zext i8 %b27 to i16
  %a27 = or i16 %z27, 12544
  %d27 = inttoptr i16 %a27 to ptr
  store volatile i8 173, ptr %d27
  %b28 = add i8 %start, 28
  %z28 = zext i8 %b28 to i16
  %a28 = or i16 %z28, 12544
  %d28 = inttoptr i16 %a28 to ptr
  store volatile i8 173, ptr %d28
  %b29 = add i8 %start, 29
  %z29 = zext i8 %b29 to i16
  %a29 = or i16 %z29, 12544
  %d29 = inttoptr i16 %a29 to ptr
  store volatile i8 173, ptr %d29
  %b30 = add i8 %start, 30
  %z30 = zext i8 %b30 to i16
  %a30 = or i16 %z30, 12544
  %d30 = inttoptr i16 %a30 to ptr
  store volatile i8 173, ptr %d30
  %b31 = add i8 %start, 31
  %z31 = zext i8 %b31 to i16
  %a31 = or i16 %z31, 12544
  %d31 = inttoptr i16 %a31 to ptr
  store volatile i8 173, ptr %d31
  ret void
}
