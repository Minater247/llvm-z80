; RUN: llc -stop-after=instruction-select -verify-machineinstrs %s -o - | FileCheck %s
; RUN: %python %S/Inputs/page-cursor-calls.py llc %s %t.dir
;
; Variable pages remain live across calls. Keep each updated cursor in a pair;
; constant pages retain independent lanes that can be rematerialized cheaply.
target triple = "z80"
declare void @clobber()

define i16 @forward(i16 %cursor) {
; CHECK-LABEL: name: forward
; CHECK-COUNT-2: INCL16
  %page = and i16 %cursor, -256
  %p0 = inttoptr i16 %cursor to ptr
  store volatile i8 17, ptr %p0
  call void @clobber()
  %n1 = add i16 %cursor, 1
  %l1 = and i16 %n1, 255
  %a1 = or i16 %page, %l1
  %p1 = inttoptr i16 %a1 to ptr
  store volatile i8 29, ptr %p1
  call void @clobber()
  br label %next
next:
  %n2 = add i16 %cursor, 2
  %l2 = and i16 %n2, 255
  %a2 = or i16 %page, %l2
  %p2 = inttoptr i16 %a2 to ptr
  store volatile i8 43, ptr %p2
  ret i16 %a2
}

define i16 @backward(i16 %cursor) {
; CHECK-LABEL: name: backward
; CHECK-COUNT-2: DECL16
  %page = and i16 %cursor, -256
  %p0 = inttoptr i16 %cursor to ptr
  store volatile i8 17, ptr %p0
  call void @clobber()
  %n1 = add i16 %cursor, -1
  %l1 = and i16 %n1, 255
  %a1 = or i16 %page, %l1
  %p1 = inttoptr i16 %a1 to ptr
  store volatile i8 29, ptr %p1
  call void @clobber()
  br label %next
next:
  %n2 = add i16 %cursor, -2
  %l2 = and i16 %n2, 255
  %a2 = or i16 %page, %l2
  %p2 = inttoptr i16 %a2 to ptr
  store volatile i8 43, ptr %p2
  ret i16 %a2
}
