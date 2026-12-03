; RUN: llc -O2 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: %python %S/Inputs/split-byte-shifts.py llc %t.dir

target triple = "z80"
define i16 @xor_high(i16 %value, i8 %byte) minsize optsize {
; CHECK-LABEL: xor_high:
; CHECK: {{^[ \t]+xor[ \t]}}
; CHECK-NOT: {{^[ \t]+xor[ \t]}}
; CHECK: ret
 %wide = zext i8 %byte to i16
 %shift = shl i16 %wide, 8
 %result = xor i16 %value, %shift
 ret i16 %result
}
define i16 @or_low(i16 %value, i16 %other) minsize optsize {
 %shift = lshr i16 %other, 8
 %result = or i16 %value, %shift
 ret i16 %result
}
define i16 @xor_signed(i16 %value, i16 %other) minsize optsize {
 %shift = ashr i16 %other, 8
 %result = xor i16 %value, %shift
 ret i16 %result
}
