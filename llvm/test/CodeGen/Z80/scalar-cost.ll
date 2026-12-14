; RUN: opt -passes='print<cost-model>' -disable-output %s 2>&1 | FileCheck %s --check-prefix=SPEED
; RUN: opt -passes='print<cost-model>' -cost-kind=latency -disable-output %s 2>&1 | FileCheck %s --check-prefix=SPEED
; RUN: opt -passes='print<cost-model>' -cost-kind=code-size -disable-output %s 2>&1 | FileCheck %s --check-prefix=SIZE
; RUN: opt -mcpu=z180 -passes='print<cost-model>' -disable-output %s 2>&1 | FileCheck %s --check-prefix=Z180

target triple = "z80"

@byte = external global i8
@word = external global i16

; SPEED: cost of 2 for instruction: %indirect =
; SPEED: cost of 3 for instruction: %absolute =
; SPEED: cost of 5 for instruction: %indexed =
; SPEED: cost of 5 for instruction: %indirect16 =
; SPEED: cost of 4 for instruction: %absolute16 =
; SPEED: cost of 10 for instruction: %indexed16 =
; SPEED: cost of 5 for instruction: %outside =
; SPEED: cost of 3 for instruction: store volatile i8
; SPEED: cost of 10 for instruction: store volatile i16
; SIZE: cost of 1 for instruction: %indirect =
; SIZE: cost of 3 for instruction: %absolute =
; SIZE: cost of 3 for instruction: %indexed =
; SIZE: cost of 3 for instruction: %indirect16 =
; SIZE: cost of 3 for instruction: %absolute16 =
; SIZE: cost of 6 for instruction: %indexed16 =
; SIZE: cost of 3 for instruction: %outside =
; SIZE: cost of 3 for instruction: store volatile i8
; SIZE: cost of 6 for instruction: store volatile i16
; Z180: cost of 1 for instruction: %indexed16 =

define void @memory(ptr %p) {
  %first = getelementptr i8, ptr %p, i16 -128
  %last = getelementptr i8, ptr %p, i16 127
  %pair = getelementptr i8, ptr %p, i16 126
  %indirect = load volatile i8, ptr %p
  %absolute = load volatile i8, ptr @byte
  %indexed = load volatile i8, ptr %last
  %indirect16 = load volatile i16, ptr %p
  %absolute16 = load volatile i16, ptr @word
  %indexed16 = load volatile i16, ptr %pair
  %outside = load volatile i16, ptr %last
  store volatile i8 %indirect, ptr @byte
  store volatile i16 %indirect16, ptr %first
  ret void
}

; SPEED: cost of 2 for instruction: %inc =
; SPEED: cost of 5 for instruction: %diff =
; SPEED: cost of 6 for instruction: %bits =
; SPEED: cost of 1 for instruction: %low =
; SPEED: cost of 7 for instruction: %product =
; SIZE: cost of 1 for instruction: %inc =
; SIZE: cost of 3 for instruction: %diff =
; SIZE: cost of 6 for instruction: %bits =
; SIZE: cost of 1 for instruction: %low =
; SIZE: cost of 3 for instruction: %product =
; Z180: cost of 1 for instruction: %diff =

define i16 @arithmetic(i16 %a, i16 %b) {
  %inc = add i16 %a, 1
  %diff = sub i16 %inc, %b
  %bits = xor i16 %diff, %a
  %low = and i16 %bits, 255
  %product = mul i16 %low, %b
  ret i16 %product
}
