; RUN: llc -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/integer-word-fields.py llc %s

target triple = "z80"

; CHECK-LABEL: fields:
; CHECK: ld{{.*}}(iy + 2)
; CHECK: ld{{.*}}(iy + 3)
; CHECK: ld{{.*}}(iy + 2),
; CHECK: ld{{.*}}(iy + 3),
define i16 @fields(i16 %base, i16 %delta) optsize minsize {
  %address = add i16 %base, 2
  %word = inttoptr i16 %address to ptr
  %value = load volatile i16, ptr %word, align 1
  %p = inttoptr i16 %base to ptr
  %field = getelementptr i8, ptr %p, i16 4
  %byte = load volatile i8, ptr %field, align 1
  %result = add i16 %value, %delta
  store volatile i16 %result, ptr %word, align 1
  store volatile i8 %byte, ptr %field, align 1
  ret i16 %result
}

define i16 @negative(i16 %base, i16 %delta) optsize minsize {
  %address = add i16 %base, -128
  %word = inttoptr i16 %address to ptr
  %value = load volatile i16, ptr %word, align 1
  %p = inttoptr i16 %base to ptr
  %field = getelementptr i8, ptr %p, i16 4
  %byte = load volatile i8, ptr %field, align 1
  %result = add i16 %value, %delta
  store volatile i16 %result, ptr %word, align 1
  store volatile i8 %byte, ptr %field, align 1
  ret i16 %result
}

define i16 @last_word(i16 %base, i16 %delta) optsize minsize {
  %address = add i16 %base, 126
  %word = inttoptr i16 %address to ptr
  %value = load volatile i16, ptr %word, align 1
  %p = inttoptr i16 %base to ptr
  %field = getelementptr i8, ptr %p, i16 4
  %byte = load volatile i8, ptr %field, align 1
  %result = add i16 %value, %delta
  store volatile i16 %result, ptr %word, align 1
  store volatile i8 %byte, ptr %field, align 1
  ret i16 %result
}

define i16 @crossing(i16 %base, i16 %delta) optsize minsize {
  %address = add i16 %base, 127
  %word = inttoptr i16 %address to ptr
  %value = load volatile i16, ptr %word, align 1
  %p = inttoptr i16 %base to ptr
  %field = getelementptr i8, ptr %p, i16 4
  %byte = load volatile i8, ptr %field, align 1
  %result = add i16 %value, %delta
  store volatile i16 %result, ptr %word, align 1
  store volatile i8 %byte, ptr %field, align 1
  ret i16 %result
}

define i16 @outside(i16 %base, i16 %delta) optsize minsize {
  %address = add i16 %base, 128
  %word = inttoptr i16 %address to ptr
  %value = load volatile i16, ptr %word, align 1
  %p = inttoptr i16 %base to ptr
  %field = getelementptr i8, ptr %p, i16 4
  %byte = load volatile i8, ptr %field, align 1
  %result = add i16 %value, %delta
  store volatile i16 %result, ptr %word, align 1
  store volatile i8 %byte, ptr %field, align 1
  ret i16 %result
}
