; RUN: llc -verify-machineinstrs -stop-after=ir-translator %s -o - | FileCheck %s
; RUN: llc -verify-machineinstrs %s -o /dev/null
target triple = "z80"

declare void @llvm.memcpy.p0.p0.i16(ptr, ptr, i16, i1 immarg)

define internal fastcc void @copy(i16 %count, i16 %to, ptr %from) noinline {
entry:
  br label %loop
loop:
  %dst = phi i16 [ %to, %entry ], [ %next, %loop ]
  %src = phi ptr [ %from, %entry ], [ %src, %loop ]
  %p = getelementptr i8, ptr null, i16 %dst
  call void @llvm.memcpy.p0.p0.i16(ptr %p, ptr %src, i16 %count, i1 false)
  %next = add i16 %dst, %count
  %again = icmp ne i16 %next, 0
  br i1 %again, label %loop, label %exit
exit:
  ret void
}

define void @run(i16 %n, i16 %to, ptr %from) {
  call fastcc void @copy(i16 %n, i16 %to, ptr %from)
  ret void
}

; CHECK-LABEL: name: {{ *}}run
; CHECK: CALL16 @copy, {{.*}}implicit $bc, implicit $de, implicit $hl
