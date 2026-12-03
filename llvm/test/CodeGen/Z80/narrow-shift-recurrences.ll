; RUN: llc -stop-before=ir-translator -verify-machineinstrs %s -o - | FileCheck %s
; RUN: %python %S/Inputs/narrow-shift-recurrences.py llc %s %t.dir
; RUN: llc -mcpu=z180 -verify-machineinstrs %s -o /dev/null
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o /dev/null

target triple = "z80"

; CHECK-LABEL: define void @logical(
; CHECK: %value.byte = phi i8
; CHECK: %next.byte = lshr i8 %value.byte, 1
define void @logical(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr i16 %value, 1
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @arithmetic(
; CHECK: %value.byte = phi i8
; CHECK: %next.byte = lshr i8 %value.byte, 1
define void @arithmetic(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = ashr i16 %value, 1
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @large_shift(
; CHECK: %value.byte = phi i8
define void @large_shift(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr i16 %value, 8
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @exact_shift(
; CHECK: %value.byte = phi i8
; CHECK: %next.byte = lshr exact i8 %value.byte, 1
define void @exact_shift(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr exact i16 %value, 1
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @unknown(
; CHECK: %value = phi i16
define void @unknown(i16 %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr i16 %value, 1
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @growth(
; CHECK: %value = phi i16
define void @growth(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = shl i16 %value, 1
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @variable_shift(
; CHECK: %value = phi i16
define void @variable_shift(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr i16 %value, %amount
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @step_observation(
; CHECK: %value.byte = phi i8
define void @step_observation(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr i16 %value, 1
  store volatile i16 %next, ptr inttoptr (i16 24580 to ptr)
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @constant_count(
; CHECK: phi i8
; CHECK: lshr i8
define void @constant_count(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ 9, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr i16 %value, 1
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @nine_bits(
; CHECK: %value = phi i16
define void @nine_bits(i16 range(i16 0, 512) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %count, %entry ], [ %left, %body ]
  %done = icmp eq i8 %remaining, 0
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr i16 %value, 1
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; Narrowing retains the rotated countdown when no wide value escapes.
; CHECK-LABEL: define void @serial(
; CHECK: %value{{.*}}.byte = phi i8
; CHECK-NOT: icmp
; CHECK: lshr i8
; CHECK: icmp eq i8
; CHECK: br i1

define void @serial(i16 range(i16 0, 256) %initial, i8 %count, i16 %amount) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %bit = phi i8 [ 0, %entry ], [ %advanced, %body ]
  %done = icmp eq i8 %bit, 9
  br i1 %done, label %exit, label %body
body:
  %byte = trunc i16 %value to i8
  store volatile i8 %byte, ptr inttoptr (i16 24576 to ptr)
  %next = lshr i16 %value, 1
  %advanced = add nuw nsw i8 %bit, 1
  br label %header
exit:
  call void asm sideeffect "", "~{memory}"()
  ret void
}
