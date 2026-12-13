; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -regalloc=greedy -verify-machineinstrs %s -o - | FileCheck %s
target triple = "z80"

declare void @flush()
declare void @consume(ptr)

; CHECK-LABEL: work:
; CHECK-NOT: push
; CHECK: jr nz,
; CHECK: call flush
; CHECK-NEXT: ret
; CHECK: push ix
; CHECK: call consume
; CHECK: ld sp, ix
; CHECK-NEXT: pop ix
; CHECK-NEXT: ret
define void @work(i8 %cond) minsize optsize nounwind {
  %buf = alloca [4 x i8], align 1
  %done = icmp eq i8 %cond, 0
  br i1 %done, label %fast, label %slow, !prof !0
fast:
  call void @flush()
  br label %exit
slow:
  store volatile i8 %cond, ptr %buf
  call void @consume(ptr %buf)
  br label %exit
exit:
  ret void
}

; CHECK-LABEL: odd:
; CHECK-NOT: push
; CHECK: jr nz,
; CHECK: call flush
; CHECK-NEXT: ret
; CHECK: push ix
; CHECK: dec sp
; CHECK: call consume
; CHECK: ld sp, ix
; CHECK-NEXT: pop ix
; CHECK-NEXT: ret
define void @odd(i8 %cond) minsize optsize nounwind {
  %buf = alloca [3 x i8], align 1
  %done = icmp eq i8 %cond, 0
  br i1 %done, label %fast, label %slow, !prof !0
fast:
  call void @flush()
  br label %exit
slow:
  store volatile i8 %cond, ptr %buf
  call void @consume(ptr %buf)
  br label %exit
exit:
  ret void
}

; CHECK-LABEL: byte:
; CHECK-NOT: push
; CHECK: jr nz,
; CHECK: call flush
; CHECK-NEXT: ret
; CHECK: push ix
; CHECK: dec sp
; CHECK: inc sp
; CHECK-NEXT: pop ix
; CHECK-NEXT: ret
define void @byte(i8 %cond) minsize optsize nounwind {
  %buf = alloca [1 x i8], align 1
  %done = icmp eq i8 %cond, 0
  br i1 %done, label %fast, label %slow, !prof !0
fast:
  call void @flush()
  br label %exit
slow:
  store volatile i8 %cond, ptr %buf
  br label %exit
exit:
  ret void
}

; CHECK-LABEL: both:
; CHECK: push ix
; CHECK: jr nz,
; CHECK: call flush
; CHECK: ld sp, ix
; CHECK-NEXT: pop ix
; CHECK: ret
; CHECK: call consume
define void @both(i8 %cond) minsize optsize nounwind {
  %buf = alloca [4 x i8], align 1
  %done = icmp eq i8 %cond, 0
  br i1 %done, label %fast, label %slow, !prof !0
fast:
  store volatile i8 %cond, ptr %buf
  call void @flush()
  br label %exit
slow:
  call void @consume(ptr %buf)
  br label %exit
exit:
  ret void
}

; CHECK-LABEL: unwind:
; CHECK: push ix
; CHECK: .cfi_def_cfa_register
; CHECK: call flush
; CHECK: ld sp, ix
; CHECK-NEXT: pop ix
; CHECK: ret
; CHECK: call consume
define void @unwind(i8 %cond) minsize optsize uwtable {
  %buf = alloca [4 x i8], align 1
  %done = icmp eq i8 %cond, 0
  br i1 %done, label %fast, label %slow, !prof !0
fast:
  call void @flush()
  br label %exit
slow:
  store volatile i8 %cond, ptr %buf
  call void @consume(ptr %buf)
  br label %exit
exit:
  ret void
}

!0 = !{!"branch_weights", i32 10, i32 1}
