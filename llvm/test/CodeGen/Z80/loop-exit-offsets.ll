; RUN: llc -O2 -disable-lsr -verify-machineinstrs -stop-before=ir-translator %s -o - | FileCheck %s
; RUN: %python %S/Inputs/loop-exit-offsets.py llc %s
; CHECK: cursor.end
; CHECK: cursor.exit = phi i16
; A shared tail observes the next byte after a partially consumed group.
target triple = "z80"
define i16 @exit_offset(i16 %start, i8 %groups, i8 %choice) minsize optsize {
entry:
  %low = and i16 %start, 255
  %initial = or i16 %low, 24576
  %empty = icmp eq i8 %groups, 0
  br i1 %empty, label %tail, label %dispatch
dispatch:
  %which = icmp eq i8 %choice, 0
  br i1 %which, label %enterA, label %enterB
enterA:
  br label %loopA
loopA:
  %cursorA = phi i16 [ %initial, %enterA ], [ %nextA, %latchA ]
  %countA = phi i8 [ %groups, %enterA ], [ %leftA, %latchA ]
  %offsetA0 = add nuw nsw i16 %cursorA, 0
  %lowA0 = and i16 %offsetA0, 255
  %addressA0 = or i16 %lowA0, 24576
  %ptrA0 = inttoptr i16 %addressA0 to ptr
  %byteA0 = load volatile i8, ptr %ptrA0
  store volatile i8 %byteA0, ptr inttoptr (i16 16384 to ptr)
  %offsetA1 = add nuw nsw i16 %cursorA, 1
  %lowA1 = and i16 %offsetA1, 255
  %addressA1 = or i16 %lowA1, 24576
  %ptrA1 = inttoptr i16 %addressA1 to ptr
  %byteA1 = load volatile i8, ptr %ptrA1
  store volatile i8 %byteA1, ptr inttoptr (i16 16384 to ptr)
  %offsetA2 = add nuw nsw i16 %cursorA, 2
  %lowA2 = and i16 %offsetA2, 255
  %addressA2 = or i16 %lowA2, 24576
  %ptrA2 = inttoptr i16 %addressA2 to ptr
  %byteA2 = load volatile i8, ptr %ptrA2
  store volatile i8 %byteA2, ptr inttoptr (i16 16384 to ptr)
  %doneA = icmp eq i8 %countA, 1
  br i1 %doneA, label %exitA, label %latchA
latchA:
  %advanceA = add i16 %cursorA, 5
  %nextlowA = and i16 %advanceA, 255
  %nextA = or i16 %nextlowA, 24576
  %leftA = add i8 %countA, -1
  br label %loopA
exitA:
  br label %tail
enterB:
  br label %loopB
loopB:
  %cursorB = phi i16 [ %initial, %enterB ], [ %nextB, %latchB ]
  %countB = phi i8 [ %groups, %enterB ], [ %leftB, %latchB ]
  %offsetB0 = add nuw nsw i16 %cursorB, 0
  %lowB0 = and i16 %offsetB0, 255
  %addressB0 = or i16 %lowB0, 24576
  %ptrB0 = inttoptr i16 %addressB0 to ptr
  %byteB0 = load volatile i8, ptr %ptrB0
  store volatile i8 %byteB0, ptr inttoptr (i16 16384 to ptr)
  %offsetB1 = add nuw nsw i16 %cursorB, 1
  %lowB1 = and i16 %offsetB1, 255
  %addressB1 = or i16 %lowB1, 24576
  %ptrB1 = inttoptr i16 %addressB1 to ptr
  %byteB1 = load volatile i8, ptr %ptrB1
  store volatile i8 %byteB1, ptr inttoptr (i16 16384 to ptr)
  %offsetB2 = add nuw nsw i16 %cursorB, 2
  %lowB2 = and i16 %offsetB2, 255
  %addressB2 = or i16 %lowB2, 24576
  %ptrB2 = inttoptr i16 %addressB2 to ptr
  %byteB2 = load volatile i8, ptr %ptrB2
  store volatile i8 %byteB2, ptr inttoptr (i16 16384 to ptr)
  %doneB = icmp eq i8 %countB, 1
  br i1 %doneB, label %exitB, label %latchB
latchB:
  %advanceB = add i16 %cursorB, 6
  %nextlowB = and i16 %advanceB, 255
  %nextB = or i16 %nextlowB, 24576
  %leftB = add i8 %countB, -1
  br label %loopB
exitB:
  br label %tail
tail:
  %base = phi i16 [ %initial, %entry ], [ %cursorA, %exitA ], [ %cursorB, %exitB ]
  %end = add i16 %base, 3
  %endbyte = and i16 %end, 255
  %result = or i16 %endbyte, 24576
  ret i16 %result
}

; Duplicate exit edges share one computed value in the replacement PHI.
; CHECK-LABEL: define i16 @duplicate_edges(
; CHECK: [[END:%[^ ]+]] = add i16 %advanced, 1
; CHECK: cursor.exit = phi i16 {{.*}}[ [[END]], %loop ], [ [[END]], %loop ]
define i16 @duplicate_edges(i16 %start, i8 %choice) minsize optsize {
entry:
  %empty = icmp eq i8 %choice, 0
  br i1 %empty, label %exit, label %loop
loop:
  %base = phi i16 [ %start, %entry ], [ %advanced, %loop ]
  %advanced = add i16 %base, 2
  store volatile i16 %advanced, ptr inttoptr (i16 16384 to ptr)
  switch i8 %choice, label %loop [ i8 1, label %exit
                                 i8 2, label %exit ]
exit:
  %last = phi i16 [ %start, %entry ], [ %base, %loop ], [ %base, %loop ]
  %result = add i16 %last, 3
  ret i16 %result
}

; A candidate on a different branch cannot supply the exit edge.
; CHECK-LABEL: define i16 @conditional_advance(
; CHECK-NOT: cursor.exit
; CHECK: %result = add i16 %last, -3
; CHECK: ret i16 %result
define i16 @conditional_advance(i16 %start, i1 %done) minsize optsize {
entry:
  br i1 %done, label %exit, label %loop
loop:
  %base = phi i16 [ %start, %entry ], [ %advanced, %latch ]
  br i1 %done, label %exit, label %latch
latch:
  %advanced = add i16 %base, -2
  store volatile i16 %advanced, ptr inttoptr (i16 16384 to ptr)
  br label %loop
exit:
  %last = phi i16 [ %start, %entry ], [ %base, %loop ]
  %result = add i16 %last, -3
  ret i16 %result
}
