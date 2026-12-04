; RUN: llc -mtriple=z80 -verify-machineinstrs %s -o - | FileCheck %s

define i16 @apply(ptr %callback, i16 %arg) {
; CHECK-LABEL: apply:
; CHECK: call _indcallhl
  %result = call i16 %callback(i16 %arg)
  %next = add i16 %result, 1
  ret i16 %next
}
