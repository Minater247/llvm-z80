; RUN: llc -stop-before=ir-translator -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -stop-before=loop-reduce -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=EARLY
; RUN: %python %S/Inputs/narrow-counter-recurrences.py llc %s %t.dir

target triple = "z80"

; CHECK-LABEL: define void @byte(
; CHECK: %value.byte = phi i8
define void @byte(i16 range(i16 0, 256) %initial, i8 %abort) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %abort, %entry ], [ %left, %body ]
  %enough = icmp uge i16 %value, 7
  br i1 %enough, label %check, label %exit
check:
  %stop = icmp eq i8 %remaining, 0
  br i1 %stop, label %exit, label %body
body:
  %next = add i16 %value, -7
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @unit(
; CHECK: %value.byte = phi i8
define void @unit(i16 range(i16 0, 256) %initial, i8 %abort) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %abort, %entry ], [ %left, %body ]
  %enough = icmp uge i16 %value, 1
  br i1 %enough, label %check, label %exit
check:
  %stop = icmp eq i8 %remaining, 0
  br i1 %stop, label %exit, label %body
body:
  %next = add i16 %value, -1
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @maximum(
; CHECK: %value.byte = phi i8
define void @maximum(i16 range(i16 0, 256) %initial, i8 %abort) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %abort, %entry ], [ %left, %body ]
  %enough = icmp uge i16 %value, 255
  br i1 %enough, label %check, label %exit
check:
  %stop = icmp eq i8 %remaining, 0
  br i1 %stop, label %exit, label %body
body:
  %next = add i16 %value, -255
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @underflow(
; CHECK: %value = phi i16
define void @underflow(i16 range(i16 0, 256) %initial, i8 %abort) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %abort, %entry ], [ %left, %body ]
  %enough = icmp uge i16 %value, 6
  br i1 %enough, label %check, label %exit
check:
  %stop = icmp eq i8 %remaining, 0
  br i1 %stop, label %exit, label %body
body:
  %next = add i16 %value, -7
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @unknown(
; CHECK: %value = phi i16
define void @unknown(i16 %initial, i8 %abort) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %abort, %entry ], [ %left, %body ]
  %enough = icmp uge i16 %value, 7
  br i1 %enough, label %check, label %exit
check:
  %stop = icmp eq i8 %remaining, 0
  br i1 %stop, label %exit, label %body
body:
  %next = add i16 %value, -7
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @wide_step(
; CHECK: %value = phi i16
define void @wide_step(i16 range(i16 0, 256) %initial, i8 %abort) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %remaining = phi i8 [ %abort, %entry ], [ %left, %body ]
  %enough = icmp uge i16 %value, 256
  br i1 %enough, label %check, label %exit
check:
  %stop = icmp eq i8 %remaining, 0
  br i1 %stop, label %exit, label %body
body:
  %next = add i16 %value, -256
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  %left = add i8 %remaining, -1
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @countup(
; CHECK: %value.byte = phi i8
define void @countup(i16 range(i16 0, 256) %initial, i8 %limit) minsize optsize {
entry:
  %bound = zext i8 %limit to i16
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %more = icmp ult i16 %value, %bound
  br i1 %more, label %check, label %exit
check:
  %low = trunc i16 %value to i8
  %odd = and i8 %low, 1
  %skip = icmp eq i8 %odd, 0
  br i1 %skip, label %body, label %output
output:
  store volatile i8 %low, ptr inttoptr (i16 24580 to ptr)
  br label %body
body:
  %next = add i16 %value, 1
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @overflow(
; CHECK: %value = phi i16
define void @overflow(i16 range(i16 0, 256) %initial, i8 %limit) minsize optsize {
entry:
  %bound = zext i8 %limit to i16
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %more = icmp ult i16 %value, %bound
  br i1 %more, label %check, label %exit
check:
  %low = trunc i16 %value to i8
  %odd = and i8 %low, 1
  %skip = icmp eq i8 %odd, 0
  br i1 %skip, label %body, label %output
output:
  store volatile i8 %low, ptr inttoptr (i16 24580 to ptr)
  br label %body
body:
  %next = add i16 %value, 2
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  br label %header
exit:
  store volatile i16 %value, ptr inttoptr (i16 24578 to ptr)
  ret void
}

; CHECK-LABEL: define void @exit_comparison(
; CHECK: %value.byte = phi i8
; CHECK: icmp ult i8
; CHECK-NOT: icmp ult i16
; EARLY-LABEL: define void @exit_comparison(
; EARLY: %exit.value.byte = phi i8
; EARLY: icmp ult i8 %exit.value.byte, %limit
define void @exit_comparison(i16 range(i16 0, 256) %initial, i8 %limit) minsize optsize {
entry:
  br label %header
header:
  %value = phi i16 [ %initial, %entry ], [ %next, %body ]
  %more = icmp uge i16 %value, 7
  br i1 %more, label %body, label %exit
body:
  %next = add i16 %value, -7
  store volatile i16 %next, ptr inttoptr (i16 24576 to ptr)
  br label %header
exit:
  %exit.value = phi i16 [ %value, %header ]
  %bound = zext i8 %limit to i16
  %below = icmp ult i16 %exit.value, %bound
  %result = zext i1 %below to i16
  store volatile i16 %result, ptr inttoptr (i16 24578 to ptr)
  ret void
}
