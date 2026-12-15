; RUN: %python %S/Inputs/short-copy-cost.py llc llvm-nm %s %t.o
; RUN: llc -mcpu=ez80 -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=EZ16
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=ADL

target triple = "z80"

declare void @llvm.memcpy.p0.p0.i16(ptr, ptr, i16, i1 immarg)

define void @small0(ptr %dst, ptr %src) minsize optsize {
  ret void
}

define void @small1(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 1, i1 false)
  ret void
}

define void @small2(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 2, i1 false)
  ret void
}

define void @small3(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 3, i1 false)
  ret void
}

define void @small4(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 4, i1 false)
  ret void
}

define void @small5(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 5, i1 false)
  ret void
}

define void @small6(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 6, i1 false)
  ret void
}

define void @fast0(ptr %dst, ptr %src) {
  ret void
}

define void @fast1(ptr %dst, ptr %src) {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 1, i1 false)
  ret void
}

define void @fast2(ptr %dst, ptr %src) {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 2, i1 false)
  ret void
}

; EZ16-LABEL: fast3:
; EZ16: ld bc, 3
; EZ16-NEXT: ldir
; ADL-LABEL: fast3:
; ADL: ldi{{$}}
; ADL-NEXT: ldi{{$}}
; ADL-NEXT: ldi{{$}}
define void @fast3(ptr %dst, ptr %src) {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 3, i1 false)
  ret void
}

; ADL-LABEL: fast4:
; ADL: ld bc, 4
; ADL-NEXT: ldir
define void @fast4(ptr %dst, ptr %src) {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 4, i1 false)
  ret void
}

define void @fast5(ptr %dst, ptr %src) {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 5, i1 false)
  ret void
}

define void @fast6(ptr %dst, ptr %src) {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 6, i1 false)
  ret void
}
