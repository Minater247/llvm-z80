; RUN: llc -verify-machineinstrs -stop-after=ir-translator %s -o - | FileCheck %s
; RUN: llc -verify-machineinstrs %s -o /dev/null
; RUN: %python %S/Inputs/fastcc.py llc
target triple = "z80"
@out = external global i8
@escape = global ptr @indirect

define internal fastcc void @emit(i8 %v) noinline {
  store volatile i8 %v, ptr @out
  ret void
}

define internal fastcc i8 @indirect(i8 %v) noinline {
  %r = xor i8 %v, 42
  ret i8 %r
}

define fastcc i8 @public(i8 %v) noinline {
  %r = xor i8 %v, 42
  ret i8 %r
}

define internal fastcc i16 @advance(i16 %x) noinline {
  %next = add i16 %x, 1
  ret i16 %next
}

define internal fastcc void @indexed(i16 %x, i8 %v, i16 %y) noinline {
  %p = getelementptr i8, ptr null, i16 %x
  %addr = getelementptr i8, ptr %p, i16 3
  store volatile i8 %v, ptr %addr
  store volatile i16 %y, ptr %p
  ret void
}

define void @test(i16 %a, i8 %b) {
  %v = call fastcc i8 @indirect(i8 %b)
  %w = call fastcc i8 @public(i8 %v)
  call fastcc void @emit(i8 %w)
  %n = call fastcc i16 @advance(i16 %a)
  call fastcc void @indexed(i16 %a, i8 %v, i16 %n)
  ret void
}

define void @other(i8 %x) {
  call fastcc void @emit(i8 %x)
  ret void
}

; CHECK-LABEL: name: {{ *}}indirect
; CHECK: liveins: $e
; CHECK-LABEL: name: {{ *}}public
; CHECK: liveins: $e
; CHECK-LABEL: name: {{ *}}emit
; CHECK: liveins: $a
; CHECK-LABEL: name: {{ *}}advance
; CHECK: liveins: $de
; CHECK: RET16 {{.*}}implicit $de
; CHECK-LABEL: name: {{ *}}indexed
; CHECK: liveins: $bc, $e, $iy
; CHECK-LABEL: name: {{ *}}test
; CHECK: CALL16 @indirect, {{.*}}implicit $e, implicit-def $a
; CHECK: CALL16 @public, {{.*}}implicit $e, implicit-def $a
; CHECK: CALL16 @emit, {{.*}}implicit $a
; CHECK: CALL16 @advance, {{.*}}implicit $de, implicit-def $de
; CHECK: CALL16 @indexed, {{.*}}implicit $iy, implicit $e, implicit $bc
; CHECK-LABEL: name: {{ *}}other
; CHECK: CALL16 @emit, {{.*}}implicit $a
