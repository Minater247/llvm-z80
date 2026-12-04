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
