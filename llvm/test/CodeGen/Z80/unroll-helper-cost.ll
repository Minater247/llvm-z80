; RUN: opt -passes='default<O3>' -S %s | FileCheck %s
; RUN: opt -passes='default<O3>' -unroll-max-iteration-count-to-analyze=10 -S %s | FileCheck %s --check-prefix=LIMIT

; CHECK-LABEL: define void @table(
; CHECK-NOT: mul
; CHECK: store i16 2350,
; CHECK: ret void
; CHECK-LABEL: define void @compact(
; CHECK: mul {{.*}}i16
; LIMIT-LABEL: define void @table(
; LIMIT: mul {{.*}}i16

target triple = "z80"

define void @table(ptr %dst) {
entry:
  br label %loop

loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %bias = add i16 %i, 3
  %product = mul i16 %i, %bias
  %out = getelementptr i16, ptr %dst, i16 %i
  store i16 %product, ptr %out, align 1
  %next = add nuw i16 %i, 1
  %more = icmp ult i16 %next, 48
  br i1 %more, label %loop, label %exit

exit:
  ret void
}

define void @compact(ptr %dst) minsize optsize {
entry:
  br label %loop

loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %bias = add i16 %i, 3
  %product = mul i16 %i, %bias
  %out = getelementptr i16, ptr %dst, i16 %i
  store i16 %product, ptr %out, align 1
  %next = add nuw i16 %i, 1
  %more = icmp ult i16 %next, 48
  br i1 %more, label %loop, label %exit

exit:
  ret void
}
