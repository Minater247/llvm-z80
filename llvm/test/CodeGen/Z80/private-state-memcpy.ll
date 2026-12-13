; RUN: llc -mattr=+alternate-regs -verify-machineinstrs %s -o - | FileCheck %s
;
; CHECK-LABEL: run:
; CHECK: ld hl, (cursor)
; CHECK: call advance
; CHECK-NOT: (cursor)
; CHECK: ldir
; CHECK-NOT: (cursor)
; CHECK: call advance
; CHECK: ld (cursor), hl
; CHECK-LABEL: ordered:
; CHECK: call advance
; CHECK: ld (cursor), hl
; CHECK: call memcpy
; CHECK: ld hl, (cursor)
; CHECK: call advance

target triple = "z80"
@cursor = internal global i16 0, align 1
declare void @llvm.memcpy.p0.p0.i16(ptr, ptr, i16, i1 immarg)

define internal fastcc void @advance() noinline {
  %p = load i16, ptr @cursor
  %n = add i16 %p, 1
  store i16 %n, ptr @cursor
  ret void
}

define void @run(ptr %out, ptr %in, i16 %len) minsize optsize {
  call fastcc void @advance()
  call fastcc void @advance()
  call fastcc void @advance()
  call void @llvm.memcpy.p0.p0.i16(ptr %out, ptr %in, i16 %len, i1 false)
  call fastcc void @advance()
  call fastcc void @advance()
  call fastcc void @advance()
  ret void
}

define void @ordered(ptr %out, ptr %in, i16 %len) minsize optsize {
  call fastcc void @advance()
  call fastcc void @advance()
  call fastcc void @advance()
  call void @llvm.memcpy.p0.p0.i16(ptr %out, ptr %in, i16 %len, i1 true)
  call fastcc void @advance()
  call fastcc void @advance()
  call fastcc void @advance()
  ret void
}
