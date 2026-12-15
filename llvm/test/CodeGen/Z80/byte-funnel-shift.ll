; RUN: llc -verify-machineinstrs -verify-regalloc %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/byte-funnel-shift.py %t.s
; RUN: llc -regalloc=greedy -verify-machineinstrs %s -o %t.greedy.s
; RUN: %python %S/Inputs/byte-funnel-shift.py %t.greedy.s
; RUN: llc -mattr=+alternate-regs -verify-machineinstrs %s -o %t.alt.s
; RUN: %python %S/Inputs/byte-funnel-shift.py %t.alt.s
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o /dev/null
target triple = "z80"

declare i8 @llvm.fshl.i8(i8, i8, i8)
declare i8 @llvm.fshr.i8(i8, i8, i8)

; CHECK-LABEL: left:
; CHECK: and 7
; CHECK: jr z,
; CHECK: sla
; CHECK-NEXT: rl
; CHECK: ret
define i8 @left(i8 %x, i8 %y, i8 %n) nounwind {
  %v = call i8 @llvm.fshl.i8(i8 %x, i8 %y, i8 %n)
  ret i8 %v
}

; CHECK-LABEL: right:
; CHECK: and 7
; CHECK: jr z,
; CHECK: srl
; CHECK-NEXT: rr
; CHECK: ret
define i8 @right(i8 %x, i8 %y, i8 %n) minsize optsize nounwind {
  %v = call i8 @llvm.fshr.i8(i8 %x, i8 %y, i8 %n)
  ret i8 %v
}

; CHECK-LABEL: compact:
; CHECK: and 7
; CHECK: rlc
; CHECK-NOT: srl
; CHECK: ret
define i8 @compact(i8 %x, i8 %n) minsize optsize nounwind {
  %v = call i8 @llvm.fshl.i8(i8 %x, i8 %x, i8 %n)
  ret i8 %v
}

; CHECK-LABEL: fast:
; CHECK: bit 2
; CHECK: bit 1
; CHECK: bit 0
; CHECK-NOT: srl
; CHECK: ret
define i8 @fast(i8 %x, i8 %n) nounwind {
  %v = call i8 @llvm.fshr.i8(i8 %x, i8 %x, i8 %n)
  ret i8 %v
}

define i8 @short_left(i8 %x, i8 %y) nounwind {
  %v = call i8 @llvm.fshl.i8(i8 %x, i8 %y, i8 14)
  ret i8 %v
}

define i8 @short_right(i8 %x, i8 %y) nounwind {
  %v = call i8 @llvm.fshr.i8(i8 %x, i8 %y, i8 -7)
  ret i8 %v
}

define i8 @zero(i8 %x, i8 %y) nounwind {
  %v = call i8 @llvm.fshr.i8(i8 %x, i8 %y, i8 8)
  ret i8 %v
}

; CHECK-LABEL: edge:
; CHECK: ld a, 1
; CHECK: inc
; CHECK: rrca
define i8 @edge(i8 %n) minsize optsize nounwind {
  %v = lshr i8 128, %n
  ret i8 %v
}

; CHECK-LABEL: even:
; CHECK: ld a, 3
; CHECK: inc
; CHECK: add a, a
define i8 @even(i8 %n) minsize optsize nounwind {
  %v = shl i8 6, %n
  ret i8 %v
}

; CHECK-LABEL: positive:
; CHECK: ld a, 44
; CHECK: inc
; CHECK: srl a
define i8 @positive(i8 %n) minsize optsize nounwind {
  %v = lshr i8 22, %n
  ret i8 %v
}

; CHECK-LABEL: negative:
; CHECK: ld a, 236
; CHECK: inc
; CHECK: sra a
define i8 @negative(i8 %n) minsize optsize nounwind {
  %v = ashr i8 -10, %n
  ret i8 %v
}

; CHECK-LABEL: odd:
; CHECK: ld a, 5
; CHECK: inc
; CHECK: ret z
define i8 @odd(i8 %n) minsize optsize nounwind {
  %v = shl i8 5, %n
  ret i8 %v
}

; CHECK-LABEL: sign:
; CHECK: ld a, -80
; CHECK: inc
; CHECK: ret z
define i8 @sign(i8 %n) minsize optsize nounwind {
  %v = ashr i8 -80, %n
  ret i8 %v
}
