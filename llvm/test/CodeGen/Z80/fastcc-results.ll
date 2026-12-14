; RUN: llc -mattr=+alternate-regs -verify-machineinstrs -stop-after=ir-translator %s -o - | FileCheck %s
; RUN: llc -mattr=+alternate-regs -verify-machineinstrs %s -o /dev/null
target triple = "z80"
@cursor = internal global i16 0, align 1
@result = external global i8

define internal fastcc zeroext i8 @advance(i8 %x) noinline {
  %p = load i16, ptr @cursor
  %addr = inttoptr i16 %p to ptr
  %sample = load i8, ptr %addr
  %v = xor i8 %sample, %x
  %next = add i16 %p, 1
  store i16 %next, ptr @cursor
  ret i8 %v
}

define void @run(i8 %x) {
  %a = call fastcc zeroext i8 @advance(i8 %x)
  %b = call fastcc zeroext i8 @advance(i8 %a)
  %c = call fastcc zeroext i8 @advance(i8 %b)
  %d = call fastcc zeroext i8 @advance(i8 %c)
  store i8 %d, ptr @result
  ret void
}

; CHECK-LABEL: name: {{ *}}advance
; CHECK-NOT: @cursor
; CHECK: RET16 {{.*}}implicit $[[PAIR:[a-z]+_alt]], implicit $a
; CHECK-LABEL: name: {{ *}}run
; CHECK-COUNT-4: CALL16 @advance, {{.*}}implicit $[[PAIR]], implicit-def $[[PAIR]], implicit-def $a
; CHECK: RET16
