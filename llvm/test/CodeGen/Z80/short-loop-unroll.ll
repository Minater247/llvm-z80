; RUN: opt -mtriple=z80 -passes=loop-unroll,simplifycfg -S %s | FileCheck %s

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

define void @write_sequence(ptr %port) minsize optsize {
; CHECK-LABEL: define void @write_sequence(
; CHECK: store volatile i8 0, ptr %port
; CHECK: store volatile i8 8, ptr %port
; CHECK: store volatile i8 16, ptr %port
; CHECK: store volatile i8 24, ptr %port
; CHECK-NOT: store
; CHECK: ret void
entry:
  br label %loop
loop:
  %i = phi i8 [ 0, %entry ], [ %next, %body ]
  %done = icmp eq i8 %i, 4
  br i1 %done, label %exit, label %body
body:
  %value = shl i8 %i, 3
  store volatile i8 %value, ptr %port
  %next = add i8 %i, 1
  br label %loop
exit:
  ret void
}

define void @poll_and_write(ptr %status, ptr %addr, ptr %data) minsize optsize {
; CHECK-LABEL: define void @poll_and_write(
; CHECK: load volatile i8, ptr %status
; CHECK: br i1
; CHECK: store volatile i8 1, ptr %addr
; CHECK: store volatile i8 0, ptr %data
; CHECK: load volatile i8, ptr %status
; CHECK: br i1
; CHECK: store volatile i8 2, ptr %addr
; CHECK: store volatile i8 0, ptr %data
; CHECK-NOT: store
; CHECK: ret void
entry:
  br label %loop
loop:
  %i = phi i8 [ 1, %entry ], [ %next, %write ]
  %done = icmp eq i8 %i, 3
  br i1 %done, label %exit, label %poll
poll:
  %v = load volatile i8, ptr %status
  %busy = icmp slt i8 %v, 0
  br i1 %busy, label %poll, label %write
write:
  store volatile i8 %i, ptr %addr
  store volatile i8 0, ptr %data
  %next = add i8 %i, 1
  br label %loop
exit:
  ret void
}

define void @long_sequence(ptr %port) minsize optsize {
; CHECK-LABEL: define void @long_sequence(
; CHECK: store volatile i8 %i, ptr %port
; CHECK: br i1
; CHECK: ret void
entry:
  br label %loop
loop:
  %i = phi i8 [ 0, %entry ], [ %next, %loop ]
  store volatile i8 %i, ptr %port
  %next = add i8 %i, 1
  %more = icmp ne i8 %next, 5
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; A serial shift still has to compute each successive byte after unrolling.
define void @shift_out(ptr %port, i8 %bits) minsize optsize {
; CHECK-LABEL: define void @shift_out(
; CHECK: store volatile i8 %byte, ptr %port
; CHECK: br i1
; CHECK: ret void
entry:
  br label %loop
loop:
  %i = phi i8 [ 0, %entry ], [ %next, %loop ]
  %byte = phi i8 [ %bits, %entry ], [ %shift, %loop ]
  store volatile i8 %byte, ptr %port
  %shift = lshr i8 %byte, 1
  %next = add i8 %i, 1
  %more = icmp ne i8 %next, 4
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

define i16 @fixed_page(i8 %start) minsize optsize {
; CHECK-LABEL: define i16 @fixed_page(
; CHECK-COUNT-16: store i8 0
; CHECK-NOT: br i1
; CHECK: ret i16
entry:
  %initial = zext i8 %start to i16
  br label %loop

loop:
  %offset = phi i16 [ %initial, %entry ], [ %next, %loop ]
  %count = phi i8 [ 16, %entry ], [ %left, %loop ]
  %addr = or i16 %offset, 8192
  %ptr = inttoptr i16 %addr to ptr
  store i8 0, ptr %ptr
  %inc = add i16 %offset, 1
  %next = and i16 %inc, 255
  %left = sub i8 %count, 1
  %more = icmp ne i8 %left, 0
  br i1 %more, label %loop, label %end

end:
  ret i16 %next
}
