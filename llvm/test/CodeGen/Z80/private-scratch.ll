; RUN: llc -verify-machineinstrs -stop-before=ir-translator %s -o - | FileCheck %s --implicit-check-not=@temporary
target triple = "z80"

@temporary = internal unnamed_addr global i8 0
@persistent = internal unnamed_addr global i8 0

define internal void @emit(i8 %value) nounwind noinline {
  store volatile i8 %value, ptr inttoptr (i16 1024 to ptr)
  ret void
}

; CHECK-LABEL: define i8 @run(
; CHECK: phi i8
; CHECK: call void @emit
; CHECK: store i8 {{.*}}, ptr @persistent
; CHECK: ret i8
define i8 @run(i8 %start, i8 %limit) nounwind minsize optsize {
entry:
  store i8 %start, ptr @temporary
  store i8 %start, ptr @persistent
  br label %loop
loop:
  %a = load i8, ptr @temporary
  %b = load i8, ptr @persistent
  call void @emit(i8 %a)
  %next = add i8 %a, 1
  %total = add i8 %b, %a
  store i8 %next, ptr @temporary
  store i8 %total, ptr @persistent
  %c = load i8, ptr @temporary
  %d = load i8, ptr @persistent
  %done = icmp eq i8 %c, %limit
  br i1 %done, label %exit, label %loop
exit:
  ret i8 %d
}

; CHECK-LABEL: define i8 @read_total(
; CHECK: load i8, ptr @persistent
define i8 @read_total() nounwind {
  %v = load i8, ptr @persistent
  ret i8 %v
}
