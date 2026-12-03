; RUN: llc -stop-before=ir-translator %s -o - | FileCheck %s --check-prefix=IR
; RUN: %python %S/Inputs/private-word-stores.py llc %s %t.dir
;
; A private word's unchanged byte need not be written back. Observers and
; intervening writes must still see the original whole-word semantics.
target triple = "z80"
@word = internal global i16 12544, align 1

; IR-LABEL: define void @update(
; IR: store i8 {{.*}}, ptr @word
; IR-NOT: store i16
; IR: ret void
define void @update(i16 %input) nounwind minsize optsize {
  %old = load i16, ptr @word, align 1
  %keep = and i16 %old, -256
  %changed = and i16 %input, 255
  %next = or i16 %keep, %changed
  store i16 %next, ptr @word, align 1
  ret void
}
define i16 @observe() nounwind {
  %result = load i16, ptr @word, align 1
  ret i16 %result
}
