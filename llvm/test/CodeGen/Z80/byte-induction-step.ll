; RUN: llc -mtriple=z80 -stop-after=instruction-select -verify-machineinstrs %s -o - | FileCheck %s

define void @forward(i8 %start, ptr %port) {
; CHECK-LABEL: name: forward
; CHECK: [[TMP:%[0-9]+]]:{{[a-z0-9]+}} = INC8r
; CHECK-NEXT: {{%[0-9]+}}:{{[a-z0-9]+}} = INC8r [[TMP]]
entry:
  br label %loop
loop:
  %i = phi i8 [ %start, %entry ], [ %next, %loop ]
  store volatile i8 %i, ptr %port
  %next = add i8 %i, 2
  br label %loop
}

define void @backward(i8 %start, ptr %port) {
; CHECK-LABEL: name: backward
; CHECK: [[TMP:%[0-9]+]]:{{[a-z0-9]+}} = DEC8r
; CHECK-NEXT: {{%[0-9]+}}:{{[a-z0-9]+}} = DEC8r [[TMP]]
entry:
  br label %loop
loop:
  %i = phi i8 [ %start, %entry ], [ %next, %loop ]
  store volatile i8 %i, ptr %port
  %next = sub i8 %i, 2
  br label %loop
}

define i8 @scalar(i8 %i) {
; CHECK-LABEL: name: scalar
; CHECK: ADD8ai 2
  %next = add i8 %i, 2
  ret i8 %next
}
