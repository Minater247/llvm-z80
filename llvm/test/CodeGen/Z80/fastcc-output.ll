; RUN: llc -verify-machineinstrs -stop-after=ir-translator %s -o - | FileCheck %s
; RUN: llc -verify-machineinstrs %s -o /dev/null
target triple = "z80"

%pair = type { i16, i8 }
@result = external global i8

define internal fastcc void @pair(ptr noalias sret(%pair) %out, i16 %x, i8 %y) noinline {
  %field = getelementptr i8, ptr %out, i16 2
  store i8 %y, ptr %field
  store i16 %x, ptr %out, align 1
  ret void
}

; CHECK-LABEL: define i16 @run(
; CHECK-NOT: alloca
; CHECK: call fastcc { i16, i8 } @pair(i16 %x, i8 %y)
; CHECK: extractvalue { i16, i8 }
define i16 @run(i16 %x, i8 %y) {
  %buf = alloca %pair, align 1
  call void @llvm.lifetime.start.p0(ptr %buf)
  call fastcc void @pair(ptr noalias sret(%pair) %buf, i16 %x, i8 %y)
  %field = getelementptr i8, ptr %buf, i16 2
  %b = load i8, ptr %field
  store volatile i8 %b, ptr @result
  %a = load i16, ptr %buf, align 1
  call void @llvm.lifetime.end.p0(ptr %buf)
  ret i16 %a
}

declare void @llvm.lifetime.start.p0(ptr captures(none))
declare void @llvm.lifetime.end.p0(ptr captures(none))

define internal fastcc void @overlap(ptr noalias %p, i16 %x) noinline {
  store i16 %x, ptr %p, align 1
  %q = getelementptr i8, ptr %p, i16 1
  store i8 42, ptr %q
  ret void
}

define internal fastcc void @observed(ptr noalias %p, i16 %x) noinline {
  store i16 %x, ptr %p, align 1
  ret void
}

; CHECK-LABEL: define i16 @memory(
; CHECK: call fastcc void @overlap(ptr
; CHECK: call fastcc void @observed(ptr
; CHECK: load volatile i16
define i16 @memory(i16 %x) {
  %a = alloca i16, align 1
  %b = alloca i16, align 1
  call fastcc void @overlap(ptr %a, i16 %x)
  %v = load i16, ptr %a, align 1
  call fastcc void @observed(ptr %b, i16 %v)
  %r = load volatile i16, ptr %b, align 1
  ret i16 %r
}

define internal fastcc void @full(ptr noalias %out, i16 %x) noinline {
  %q = getelementptr i8, ptr %out, i16 2
  %r = getelementptr i8, ptr %out, i16 4
  %s = getelementptr i8, ptr %out, i16 6
  store i16 %x, ptr %out, align 1
  store i16 1, ptr %q, align 1
  store i16 2, ptr %r, align 1
  store i8 3, ptr %s
  ret void
}

; CHECK-LABEL: define i16 @fields(
; CHECK: call fastcc { i16, i16, i16, i8 } @full(i16 %x)
define i16 @fields(i16 %x) {
  %buf = alloca [7 x i8], align 1
  call fastcc void @full(ptr %buf, i16 %x)
  %a = load i16, ptr %buf, align 1
  %word1 = getelementptr i8, ptr %buf, i16 2
  %word2 = getelementptr i8, ptr %buf, i16 4
  %x1 = load i16, ptr %word1, align 1
  %x2 = load i16, ptr %word2, align 1
  %sum = add i16 %a, %x1
  %total = add i16 %sum, %x2
  %p = getelementptr i8, ptr %buf, i16 6
  %b = load i8, ptr %p
  store volatile i8 %b, ptr @result
  ret i16 %total
}

; CHECK-LABEL: name: {{ *}}pair
; CHECK: RET16 {{.*}}implicit $hl, implicit $a
; CHECK-LABEL: name: {{ *}}run
; CHECK: CALL16 @pair, {{.*}}implicit-def $hl, implicit-def $a
; CHECK-LABEL: name: {{ *}}full
; CHECK: RET16 {{.*}}implicit $hl, implicit $de, implicit $bc, implicit $a
