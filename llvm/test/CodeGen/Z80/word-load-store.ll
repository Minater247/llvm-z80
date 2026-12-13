; RUN: llc -mtriple=z80 -O2 -verify-machineinstrs -stop-after=z80-prelegalizer-combiner %s -o - | FileCheck %s

@src = global i32 0
@dst = global i32 0

define i32 @second_use() {
; CHECK-LABEL: name: second_use
; CHECK: [[WORD:%[0-9]+]]:_(s32) = G_LOAD
; CHECK: G_STORE [[WORD]]
  %v = load i32, ptr @src, align 1
  store i32 %v, ptr @dst, align 1
  ret i32 %v
}

define void @overlap(ptr %p) {
; CHECK-LABEL: name: overlap
; CHECK: G_LOAD
; CHECK: G_STORE
  %next = getelementptr i8, ptr %p, i16 1
  %v = load i32, ptr %p, align 1
  store i32 %v, ptr %next, align 1
  ret void
}

define void @ordered() {
; CHECK-LABEL: name: ordered
; CHECK: G_LOAD {{.*}}volatile
; CHECK: G_STORE {{.*}}volatile
  %v = load volatile i32, ptr @src, align 1
  store volatile i32 %v, ptr @dst, align 1
  ret void
}

define void @disjoint() {
; CHECK-LABEL: name: disjoint
; CHECK: G_MEMCPY
  %v = load i32, ptr @src, align 1
  store i32 %v, ptr @dst, align 1
  ret void
}

define void @parallel(i16 %a, i16 %b, i8 %count) {
; CHECK-LABEL: name: parallel
; CHECK: G_MEMCPY
entry:
  %src = or i16 %a, -32768
  %b0 = and i16 %b, 255
  %base = or i16 %b0, 4096
  %dst = inttoptr i16 %base to ptr
  br label %loop

loop:
  %in = phi i16 [ %src, %entry ], [ %nextin, %loop ]
  %out = phi ptr [ %dst, %entry ], [ %nextout, %loop ]
  %left = phi i8 [ %count, %entry ], [ %dec, %loop ]
  %p = inttoptr i16 %in to ptr
  %v = load i32, ptr %p, align 1
  store i32 %v, ptr %out, align 1
  %nextin = add i16 %in, 10
  %nextout = getelementptr i8, ptr %out, i16 10
  %dec = sub i8 %left, 1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

define void @converging(i16 %a, i16 %b, i8 %count) {
; CHECK-LABEL: name: converging
; CHECK: G_LOAD
; CHECK: G_STORE
entry:
  %src = or i16 %a, -32768
  %b0 = and i16 %b, 255
  %base = or i16 %b0, 4096
  %dst = inttoptr i16 %base to ptr
  br label %loop

loop:
  %in = phi i16 [ %src, %entry ], [ %nextin, %loop ]
  %out = phi ptr [ %dst, %entry ], [ %nextout, %loop ]
  %left = phi i8 [ %count, %entry ], [ %dec, %loop ]
  %p = inttoptr i16 %in to ptr
  %v = load i32, ptr %p, align 1
  store i32 %v, ptr %out, align 1
  %nextin = add i16 %in, 10
  %nextout = getelementptr i8, ptr %out, i16 12
  %dec = sub i8 %left, 1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

define void @wrap(i16 %a, i16 %b, i8 %count) {
; CHECK-LABEL: name: wrap
; CHECK: G_LOAD
; CHECK: G_STORE
entry:
  %src = or i16 %a, -32768
  %base = and i16 %b, 1
  %dst = inttoptr i16 %base to ptr
  br label %loop

loop:
  %in = phi i16 [ %src, %entry ], [ %nextin, %loop ]
  %out = phi ptr [ %dst, %entry ], [ %nextout, %loop ]
  %left = phi i8 [ %count, %entry ], [ %dec, %loop ]
  %p = inttoptr i16 %in to ptr
  %v = load i32, ptr %p, align 1
  store i32 %v, ptr %out, align 1
  %nextin = add i16 %in, 10
  %nextout = getelementptr i8, ptr %out, i16 10
  %dec = sub i8 %left, 1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

define void @near(i16 %a, i16 %b, i8 %count) {
; CHECK-LABEL: name: near
; CHECK: G_LOAD
; CHECK: G_STORE
entry:
  %src = or i16 %a, 256
  %base = and i16 %b, 255
  %dst = inttoptr i16 %base to ptr
  br label %loop

loop:
  %in = phi i16 [ %src, %entry ], [ %nextin, %loop ]
  %out = phi ptr [ %dst, %entry ], [ %nextout, %loop ]
  %left = phi i8 [ %count, %entry ], [ %dec, %loop ]
  %p = inttoptr i16 %in to ptr
  %v = load i32, ptr %p, align 1
  store i32 %v, ptr %out, align 1
  %nextin = add i16 %in, 10
  %nextout = getelementptr i8, ptr %out, i16 10
  %dec = sub i8 %left, 1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop

exit:
  ret void
}
