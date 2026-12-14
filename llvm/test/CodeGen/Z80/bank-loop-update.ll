; RUN: llc -mattr=+alternate-regs -verify-machineinstrs %s -o - | FileCheck %s

; CHECK-LABEL: repeat:
; CHECK-NOT: call
; CHECK: ld (hl), 7
; CHECK-NEXT: inc hl
; CHECK-NOT: call
; CHECK: ret
; CHECK-LABEL: clipped:
; CHECK-NOT: call
; CHECK: ld (hl), 7
; CHECK-NOT: call
; CHECK: ret
; CHECK-LABEL: latch:
; CHECK-NOT: call
; CHECK: ld (hl), 7
; CHECK-NEXT: inc hl
; CHECK-NOT: call
; CHECK: ret
; CHECK-LABEL: unlikely:
; CHECK: ret z
; CHECK: call advance

; CHECK-LABEL: guarded:
; CHECK: ret z
; CHECK-NOT: call
; CHECK: ld (hl), 7
; CHECK: call advance

; CHECK-LABEL: nested:
; CHECK-NOT: call
; CHECK: ld (hl), 7
; CHECK: call advance
; CHECK: ret

; CHECK-LABEL: keep_call:
; CHECK: call advance
; CHECK: ret

target triple = "z80"
@counter = internal global i16 0, align 1

define internal fastcc void @advance() nounwind {
  %i = load i16, ptr @counter
  %p = inttoptr i16 %i to ptr
  store volatile i8 7, ptr %p
  %n = add i16 %i, 1
  store i16 %n, ptr @counter
  ret void
}

define internal fastcc void @repeat(i8 %n) nounwind minsize optsize {
entry:
  br label %loop
loop:
  %i = phi i8 [ %n, %entry ], [ %next, %loop ]
  call fastcc void @advance()
  %next = add i8 %i, -1
  %more = icmp ne i8 %next, 0
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

declare i8 @llvm.umax.i8(i8, i8)

define internal fastcc void @clipped(i8 %n) nounwind minsize optsize {
entry:
  br label %loop
loop:
  %i = phi i8 [ %n, %entry ], [ %next, %loop ]
  call fastcc void @advance()
  %limit = call i8 @llvm.umax.i8(i8 %i, i8 1)
  %next = add i8 %limit, -1
  %more = icmp ne i8 %next, 0
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

define internal fastcc void @keep_call(i8 %n) nounwind minsize optsize {
entry:
  br label %loop
loop:
  %i = phi i8 [ %n, %entry ], [ %next, %loop ]
  call fastcc void @advance() noinline
  %next = add i8 %i, -1
  %more = icmp ne i8 %next, 0
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

define internal fastcc void @latch(i8 %n) nounwind minsize optsize {
entry:
  br label %header
header:
  %i = phi i8 [ %n, %entry ], [ %next, %body ]
  %done = icmp eq i8 %i, 0
  br i1 %done, label %exit, label %body, !prof !0
body:
  call fastcc void @advance()
  %next = add i8 %i, -1
  br label %header
exit:
  ret void
}

define internal fastcc void @unlikely(i8 %n) nounwind minsize optsize {
entry:
  br label %header
header:
  %i = phi i8 [ %n, %entry ], [ %next, %body ]
  %done = icmp eq i8 %i, 0
  br i1 %done, label %exit, label %body, !prof !1
body:
  call fastcc void @advance()
  %next = add i8 %i, -1
  br label %header
exit:
  ret void
}

define internal fastcc void @guarded(i8 %n) nounwind minsize optsize {
entry:
  br label %header
header:
  %i = phi i8 [ %n, %entry ], [ %next, %latch ]
  %done = icmp eq i8 %i, 0
  br i1 %done, label %exit, label %body, !prof !0
body:
  call fastcc void @advance()
  %status = load volatile i8, ptr inttoptr (i16 20 to ptr)
  %again = icmp ne i8 %status, 0
  br i1 %again, label %extra, label %latch
extra:
  call fastcc void @advance() noinline
  br label %latch
latch:
  %next = add i8 %i, -1
  br label %header
exit:
  ret void
}

define internal fastcc void @nested(i8 %n) nounwind minsize optsize {
entry:
  br label %outer
outer:
  %i = phi i8 [ %n, %entry ], [ %next, %latch ]
  %len = load volatile i8, ptr inttoptr (i16 20 to ptr)
  %empty = icmp eq i8 %len, 0
  br i1 %empty, label %latch, label %start, !prof !0
start:
  call fastcc void @advance()
  br label %inner
inner:
  %j = phi i8 [ %len, %start ], [ %dec, %inner ]
  call fastcc void @advance() noinline
  %dec = add i8 %j, -1
  %more = icmp ne i8 %dec, 0
  br i1 %more, label %inner, label %latch
latch:
  %next = add i8 %i, -1
  %done = icmp eq i8 %next, 0
  br i1 %done, label %exit, label %outer, !prof !0
exit:
  ret void
}

define void @run(i8 %n) nounwind minsize optsize {
  call fastcc void @repeat(i8 %n)
  call fastcc void @clipped(i8 %n)
  call fastcc void @latch(i8 %n)
  call fastcc void @unlikely(i8 %n)
  call fastcc void @guarded(i8 %n)
  call fastcc void @nested(i8 %n)
  call fastcc void @keep_call(i8 %n)
  call fastcc void @advance()
  ret void
}

!0 = !{!"branch_weights", i32 1, i32 64}
!1 = !{!"branch_weights", i32 64, i32 1}
