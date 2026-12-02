; RUN: llc -stop-after=instruction-select -verify-machineinstrs %s -o - | FileCheck %s
; RUN: %python %S/Inputs/cross-call-cursors.py llc %s %t.dir
;
; Carrying an adjacent address across a call can replace the original base.
; Keeping both values live would instead increase pressure across the call.
target triple = "z80"
declare void @clobber()
declare fastcc void @indexed(ptr)

define i16 @crossing(i16 %base) optsize minsize {
; CHECK-LABEL: name: crossing
; CHECK: [[CURSOR:%[0-9]+]]:a16 = ADD16ao
; CHECK: CALL16 @clobber
; CHECK: INC16r [[CURSOR]]
entry:
  %first = add i16 %base, 2
  %p = inttoptr i16 %first to ptr
  store volatile i8 17, ptr %p
  br label %next
next:
  call void @clobber()
  %second = add i16 %base, 3
  ret i16 %second
}

define i16 @retained(i16 %base) optsize minsize {
; CHECK-LABEL: name: retained
; CHECK: ADD16ao
; CHECK: CALL16 @clobber
; CHECK-NOT: INC16r
; CHECK: ADD16ao
entry:
  %first = add i16 %base, 2
  %p = inttoptr i16 %first to ptr
  store volatile i8 17, ptr %p
  br label %next
next:
  call void @clobber()
  %second = add i16 %base, 3
  store volatile i16 %base, ptr inttoptr (i16 24576 to ptr)
  ret i16 %second
}

; Replacing the base also keeps pressure constant with an index argument.
define i16 @indexed_crossing(i16 %base) optsize minsize {
; CHECK-LABEL: name: indexed_crossing
; CHECK: [[CURSOR:%[0-9]+]]:a16 = ADD16ao
; CHECK: CALL16 @indexed{{.*}}implicit $iy
; CHECK: INC16r [[CURSOR]]
entry:
  %first = add i16 %base, 2
  %p = inttoptr i16 %first to ptr
  store volatile i8 17, ptr %p
  br label %next
next:
  call fastcc void @indexed(ptr inttoptr (i16 9000 to ptr))
  %second = add i16 %base, 3
  ret i16 %second
}
