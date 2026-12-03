; RUN: llc -O2 -mattr=+alternate-regs -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/paired-word-addresses.py %t.s
target triple = "z80"

define internal fastcc void @notify() nounwind {
  store volatile i8 1, ptr inttoptr (i16 4660 to ptr)
  ret void
}

; CHECK-LABEL: stream:
; CHECK-NOT: ix
; CHECK: ret

define fastcc void @stream(ptr %source, ptr %dest, i8 %count) optsize nounwind {
entry:
  br label %chunks
chunks:
  %remaining = phi i8 [ %count, %entry ], [ %next, %chunk.done ]
  %large = icmp ugt i8 %remaining, 7
  br i1 %large, label %chunk.start, label %tail.start
chunk.start:
  call fastcc void @notify()
  br label %chunk
chunk:
  %left = phi i8 [ 7, %chunk.start ], [ %less, %chunk ]
  %s = load i16, ptr %source, align 1
  %sn = add i16 %s, 1
  store i16 %sn, ptr %source, align 1
  %sp = inttoptr i16 %s to ptr
  %v = load i8, ptr %sp
  %d = load i16, ptr %dest, align 1
  %dn = add i16 %d, 1
  store i16 %dn, ptr %dest, align 1
  %dp = inttoptr i16 %d to ptr
  store i8 %v, ptr %dp
  %less = sub i8 %left, 1
  %done = icmp eq i8 %less, 0
  br i1 %done, label %chunk.done, label %chunk
chunk.done:
  %next = sub i8 %remaining, 7
  br label %chunks
tail.start:
  %empty = icmp eq i8 %remaining, 0
  br i1 %empty, label %exit, label %tail.init
tail.init:
  call fastcc void @notify()
  br label %tail.test
tail.test:
  %i = phi i8 [ 0, %tail.init ], [ %inext, %tail.copy ]
  %more = icmp ult i8 %i, %remaining
  br i1 %more, label %tail.check, label %exit
tail.check:
  %ping = icmp eq i8 %i, 4
  br i1 %ping, label %tail.notify, label %tail.copy
tail.notify:
  call fastcc void @notify()
  br label %tail.copy
tail.copy:
  %ts = load i16, ptr %source, align 1
  %tsn = add i16 %ts, 1
  store i16 %tsn, ptr %source, align 1
  %tsp = inttoptr i16 %ts to ptr
  %tv = load i8, ptr %tsp
  %td = load i16, ptr %dest, align 1
  %tdn = add i16 %td, 1
  store i16 %tdn, ptr %dest, align 1
  %tdp = inttoptr i16 %td to ptr
  store i8 %tv, ptr %tdp
  %inext = add i8 %i, 1
  br label %tail.test
exit:
  ret void
}
