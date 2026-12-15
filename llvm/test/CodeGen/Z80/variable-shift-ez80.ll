; RUN: llc -stop-after=legalizer -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=LEGAL
; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=z80 -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/variable-shift-i24.py %t.s
target triple = "ez80"

declare i24 @llvm.fshr.i24(i24, i24, i24)

; LEGAL-LABEL: name: lshr
; LEGAL: (s8) = G_UNMERGE_VALUES {{.*}}(s24)
; LEGAL: (s8) = G_LSHR
; LEGAL: (s24) = G_MERGE_VALUES {{.*}}(s8), {{.*}}(s8), {{.*}}(s8)
; CHECK-LABEL: lshr:
; CHECK: ret
define i24 @lshr(i24 %x, i8 %count) nounwind {
  %n = zext i8 %count to i24
  %v = lshr i24 %x, %n
  ret i24 %v
}

define i24 @shl(i24 %x, i8 %count) nounwind {
  %n = zext i8 %count to i24
  %v = shl i24 %x, %n
  ret i24 %v
}

define i24 @ashr(i24 %x, i8 %count) nounwind {
  %n = zext i8 %count to i24
  %v = ashr i24 %x, %n
  ret i24 %v
}

; CHECK-LABEL: funnel:
; CHECK: call __umodsi3
; CHECK: ret
define i24 @funnel(i24 %x, i24 %y, i24 %n) nounwind {
  %v = call i24 @llvm.fshr.i24(i24 %x, i24 %y, i24 %n)
  ret i24 %v
}
