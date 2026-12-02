; RUN: llc -O2 -stop-before=irtranslator -verify-machineinstrs %s -o - | FileCheck %s
; RUN: %python %S/Inputs/exit-cursor-comparison.py llc %s %t.dir
;
; The merged comparison tests the advanced low byte without retaining two
; original cursors and a choice-dependent comparison constant.
target triple = "z80"
define i8 @test_exit(i8 %choice) minsize optsize {
; CHECK-LABEL: define i8 @test_exit(
; CHECK: %cursor.test = and i16 %advanced, 255
; CHECK: icmp eq i16 %cursor.test, 0
entry:
  %which = icmp eq i8 %choice, 0
  br i1 %which, label %left, label %right
left:
  %a = load volatile i16, ptr inttoptr (i16 20480 to ptr)
  %nexta = add i16 %a, 4
  store volatile i16 %nexta, ptr inttoptr (i16 20482 to ptr)
  br label %exit
right:
  %b = load volatile i16, ptr inttoptr (i16 20480 to ptr)
  %nextb = add i16 %b, 2
  store volatile i16 %nextb, ptr inttoptr (i16 20482 to ptr)
  br label %exit
exit:
  %old = phi i16 [ %a, %left ], [ %b, %right ]
  %limit = phi i16 [ 252, %left ], [ 254, %right ]
  %advanced = phi i16 [ %nexta, %left ], [ %nextb, %right ]
  store volatile i16 %advanced, ptr inttoptr (i16 20484 to ptr)
  %low = and i16 %old, 255
  %done = icmp eq i16 %low, %limit
  %result = zext i1 %done to i8
  ret i8 %result
}
