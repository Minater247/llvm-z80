; RUN: opt -mtriple=z80 -passes=loop-unroll -S %s | FileCheck %s

; A page cursor wraps at the low byte even when a copy overlaps its source.
define i16 @copy(ptr %src, i16 %start) minsize optsize {
; CHECK-LABEL: define i16 @copy(
; CHECK-COUNT-5: store i8
; CHECK-NOT: br i1
; CHECK: ret i16
entry:
  br label %loop

loop:
  %cursor = phi i16 [ %start, %entry ], [ %next, %loop ]
  %count = phi i8 [ 5, %entry ], [ %left, %loop ]
  %from = getelementptr i8, ptr %src, i16 %cursor
  %value = load i8, ptr %from
  %addr = inttoptr i16 %cursor to ptr
  store i8 %value, ptr %addr
  %page = and i16 %cursor, -256
  %inc = add i16 %cursor, 1
  %lo = and i16 %inc, 255
  %next = or i16 %lo, %page
  %left = sub i8 %count, 1
  %more = icmp ne i8 %left, 0
  br i1 %more, label %loop, label %end

end:
  ret i16 %next
}

define i16 @device(ptr %src, i16 %start) minsize optsize {
; CHECK-LABEL: define i16 @device(
; CHECK: store volatile i8
; CHECK: br i1
; CHECK: ret i16
entry:
  br label %loop

loop:
  %cursor = phi i16 [ %start, %entry ], [ %next, %loop ]
  %count = phi i8 [ 5, %entry ], [ %left, %loop ]
  %from = getelementptr i8, ptr %src, i16 %cursor
  %value = load i8, ptr %from
  %addr = inttoptr i16 %cursor to ptr
  store volatile i8 %value, ptr %addr
  %page = and i16 %cursor, -256
  %inc = add i16 %cursor, 1
  %lo = and i16 %inc, 255
  %next = or i16 %lo, %page
  %left = sub i8 %count, 1
  %more = icmp ne i8 %left, 0
  br i1 %more, label %loop, label %end

end:
  ret i16 %next
}

define i16 @large(ptr %src, i16 %start) minsize optsize {
; CHECK-LABEL: define i16 @large(
; CHECK: store i8
; CHECK: br i1
; CHECK: ret i16
entry:
  br label %loop

loop:
  %cursor = phi i16 [ %start, %entry ], [ %next, %loop ]
  %count = phi i8 [ 64, %entry ], [ %left, %loop ]
  %from = getelementptr i8, ptr %src, i16 %cursor
  %value = load i8, ptr %from
  %addr = inttoptr i16 %cursor to ptr
  store i8 %value, ptr %addr
  %page = and i16 %cursor, -256
  %inc = add i16 %cursor, 1
  %lo = and i16 %inc, 255
  %next = or i16 %lo, %page
  %left = sub i8 %count, 1
  %more = icmp ne i8 %left, 0
  br i1 %more, label %loop, label %end

end:
  ret i16 %next
}

; Unrolling makes both the mask and the record offset constant.
define void @mark(ptr %records, i16 %flags) minsize optsize {
; CHECK-LABEL: define void @mark(
; CHECK-NOT: shl
; CHECK: and i16 %flags, 1
; CHECK: and i16 %flags, 2
; CHECK: and i16 %flags, 4
; CHECK-NOT: shl
; CHECK: ret void
entry:
  br label %loop

loop:
  %i = phi i8 [ 0, %entry ], [ %next, %latch ]
  %index = zext i8 %i to i16
  %mask = shl i16 1, %index
  %bit = and i16 %flags, %mask
  %enabled = icmp ne i16 %bit, 0
  br i1 %enabled, label %mark, label %latch

mark:
  %offset = shl i16 %index, 2
  %field = getelementptr i8, ptr %records, i16 %offset
  store volatile i8 1, ptr %field
  br label %latch

latch:
  %next = add i8 %i, 1
  %more = icmp ult i8 %next, 3
  br i1 %more, label %loop, label %end

end:
  ret void
}
