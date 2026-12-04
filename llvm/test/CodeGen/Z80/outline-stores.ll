; RUN: llc -mtriple=z80 -enable-machine-outliner=always -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=ez80 -enable-machine-outliner=always -verify-machineinstrs %s -o - | FileCheck %s

@device = external global i8

define void @send_first() nounwind minsize {
; CHECK-LABEL: send_first:
; CHECK: jp [[HELPER:OUTLINED_FUNCTION_[0-9]+]]
  store volatile i8 1, ptr @device
  store volatile i8 2, ptr @device
  store volatile i8 3, ptr @device
  ret void
}

define void @send_second() nounwind minsize {
; CHECK-LABEL: send_second:
; CHECK: jp [[HELPER]]
  store volatile i8 1, ptr @device
  store volatile i8 2, ptr @device
  store volatile i8 3, ptr @device
  ret void
}

; CHECK: [[HELPER]]:
; CHECK: ld ({{hl|device}}), {{1|a}}
; CHECK: ld ({{hl|device}}), {{2|a}}
; CHECK: ld ({{hl|device}}), {{3|a}}
; CHECK-NEXT: ret
