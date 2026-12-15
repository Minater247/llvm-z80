; RUN: llc -stop-after=legalizer -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=LEGAL
; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -O0 -verify-machineinstrs %s -o /dev/null
target triple = "ez80"

; LEGAL-LABEL: name: high_half
; LEGAL: [[LO:%[0-9]+]]:_(s24) = G_LOAD
; LEGAL: [[HI:%[0-9]+]]:_(s24) = G_LOAD
; LEGAL: [[B2:%[0-9]+]]:_(s8) = G_UNMERGE_VALUES [[LO]](s24)
; LEGAL: [[B3:%[0-9]+]]:_(s8), {{.*}} = G_UNMERGE_VALUES [[HI]](s24)
; LEGAL: (s16) = G_MERGE_VALUES [[B2]](s8), [[B3]](s8)
; CHECK-LABEL: high_half:
; CHECK: ret
define i16 @high_half(i32 %x) {
  %hi = lshr i32 %x, 16
  %v = trunc i32 %hi to i16
  ret i16 %v
}

declare i32 @llvm.fshl.i32(i32, i32, i32)

; CHECK-LABEL: funnel:
; CHECK: ret
define i32 @funnel(i32 %x, i32 %y, i32 %n) {
  %v = call i32 @llvm.fshl.i32(i32 %x, i32 %y, i32 %n)
  ret i32 %v
}
