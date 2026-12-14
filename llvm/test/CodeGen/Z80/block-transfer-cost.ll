; RUN: opt -passes='print<cost-model>' -cost-kind=latency -disable-output %s 2>&1 | FileCheck %s

target triple = "z80"

declare void @llvm.memcpy.p0.p0.i16(ptr, ptr, i16, i1 immarg)
declare void @llvm.memcpy.inline.p0.p0.i16(ptr, ptr, i16 immarg, i1 immarg)

; CHECK: cost of 0 for instruction: call
; CHECK: cost of 4 for instruction: call
; CHECK: cost of 24 for instruction: call
; CHECK: cost of 38 for instruction: call
; CHECK: cost of 169 for instruction: call
; CHECK: cost of 81 for instruction: call
; CHECK: cost of 4 for instruction: call
define void @copies(ptr %dst, ptr %src, i16 %n) {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 0, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 1, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 6, i1 false)
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 7, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 32, i1 false)
  %len = and i16 %n, 15
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 %len, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 %n, i1 false)
  ret void
}
