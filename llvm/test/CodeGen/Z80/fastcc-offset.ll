; RUN: llc -verify-machineinstrs -stop-after=ir-translator %s -o - | FileCheck %s
; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=ASM
target triple = "z80"

@byte = external global i8

define internal fastcc i8 @single(i16 range(i16 4608, 4864) %address) noinline {
  %p = getelementptr i8, ptr null, i16 %address
  %q = getelementptr i8, ptr %p, i16 5
  %v = load volatile i8, ptr %q
  ret i8 %v
}

define internal fastcc i8 @zero(i16 range(i16 0, 240) %address) noinline {
  %p = getelementptr i8, ptr null, i16 %address
  %q = getelementptr i8, ptr %p, i16 7
  %v = load volatile i8, ptr %q
  ret i8 %v
}

define internal fastcc i8 @cross(i16 range(i16 4607, 4864) %address) noinline {
  %p = getelementptr i8, ptr null, i16 %address
  %q = getelementptr i8, ptr %p, i16 5
  %v = load volatile i8, ptr %q
  ret i8 %v
}

define internal fastcc void @busy(i8 %byte, i16 range(i16 4608, 4864) %address) noinline {
  store volatile i8 %byte, ptr @byte
  %p = getelementptr i8, ptr null, i16 %address
  %q = getelementptr i8, ptr %p, i16 5
  store volatile i8 %byte, ptr %q
  ret void
}

define i8 @caller(i8 %x) {
  %a = call fastcc i8 @single(i16 4660)
  %b = call fastcc i8 @zero(i16 120)
  call fastcc void @busy(i8 %x, i16 4700)
  %c = tail call fastcc i8 @cross(i16 4607)
  ret i8 %c
}

define i8 @forward(i16 %p) {
  %v = tail call fastcc i8 @single(i16 %p)
  ret i8 %v
}

; CHECK-LABEL: name: {{ *}}single
; CHECK: liveins: $a
; CHECK: G_CONSTANT i8 18
; CHECK: G_MERGE_VALUES
; CHECK-LABEL: name: {{ *}}zero
; CHECK: liveins: $a
; CHECK: G_CONSTANT i8 0
; CHECK: G_MERGE_VALUES
; CHECK-LABEL: name: {{ *}}busy
; CHECK: liveins: $a, $iy
; CHECK-LABEL: name: {{ *}}cross
; CHECK: liveins: $iy
; CHECK-LABEL: name: {{ *}}caller
; CHECK: CALL16 @single, {{.*}}implicit $a,
; CHECK: CALL16 @zero, {{.*}}implicit $a,
; CHECK: CALL16 @busy, {{.*}}implicit $a, implicit $iy

; ASM-LABEL: caller:
; ASM: ld a, 52
; ASM-NEXT: call single
; ASM: ld a, 120
; ASM-NEXT: call zero
; ASM: ld iy, 4700
; ASM: call busy
; ASM: ld iy, 4607
; ASM: jp cross
; ASM-LABEL: forward:
; ASM: ld a, e
; ASM-NEXT: jp single
