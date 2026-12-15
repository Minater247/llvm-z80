; RUN: opt -passes='print<cost-model>' -cost-kind=latency -disable-output %s 2>&1 | FileCheck %s
; RUN: opt -mcpu=z180 -passes='print<cost-model>' -cost-kind=latency -disable-output %s 2>&1 | FileCheck %s --check-prefix=Z180
; RUN: opt -mcpu=ez80 -passes='print<cost-model>' -cost-kind=latency -disable-output %s 2>&1 | FileCheck %s --check-prefix=EZ16
; RUN: sed 's/i16/i24/g' %s | opt -mtriple=ez80 -mcpu=ez80 -passes='print<cost-model>' -cost-kind=latency -disable-output 2>&1 | FileCheck %s --check-prefix=ADL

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
; Z180: cost of 0 for instruction: call
; Z180: cost of 3 for instruction: call
; Z180: cost of 18 for instruction: call
; Z180: cost of 26 for instruction: call
; Z180: cost of 114 for instruction: call
; Z180: cost of 56 for instruction: call
; Z180: cost of 4 for instruction: call
; EZ16: cost of 0 for instruction: call
; EZ16: cost of 4 for instruction: call
; EZ16: cost of 23 for instruction: call
; EZ16: cost of 26 for instruction: call
; EZ16: cost of 101 for instruction: call
; ADL: cost of 0 for instruction: call
; ADL: cost of 4 for instruction: call
; ADL: cost of 24 for instruction: call
; ADL: cost of 27 for instruction: call
; ADL: cost of 102 for instruction: call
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
