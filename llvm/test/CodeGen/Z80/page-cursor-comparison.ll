; RUN: llc -O2 -stop-before=ir-translator %s -o - | FileCheck %s
; RUN: %python %S/Inputs/page-cursor-comparison.py llc %s %t.dir

target triple = "z80"

define i8 @page_test() minsize optsize {
; CHECK-LABEL: define i8 @page_test(
; CHECK: %advance = add i16 %base, 2
; CHECK: %cursor.test = and i16 %next, 255
; CHECK: icmp eq i16 %cursor.test, 0
entry:
  %base = load volatile i16, ptr inttoptr (i16 20480 to ptr)
  %high = and i16 %base, -256
  %advance = add nsw i16 %base, 2
  %low = and i16 %advance, 255
  %next = or disjoint i16 %high, %low
  store volatile i16 %next, ptr inttoptr (i16 20482 to ptr)
  br label %exit
exit:
  %old = and i16 %base, 255
  %test = icmp eq i16 %old, 254
  %carry = select i1 %test, i16 256, i16 0
  %result = add i16 %next, %carry
  store volatile i16 %result, ptr inttoptr (i16 20484 to ptr)
  %byte = zext i1 %test to i8
  ret i8 %byte
}
