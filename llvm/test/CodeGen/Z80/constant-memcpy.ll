; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o /dev/null
; RUN: %python %S/Inputs/constant-memcpy.py llc %s
;
; Constant block copies are self-contained, including memcpy.inline.
target triple = "z80"
declare void @llvm.memcpy.p0.p0.i16(ptr, ptr, i16, i1 immarg)
declare void @llvm.memcpy.inline.p0.p0.i16(ptr, ptr, i16 immarg, i1 immarg)

; CHECK-LABEL: copy0:
; CHECK-NOT: call
; CHECK: ret
define void @copy0(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 0, i1 false)
  ret void
}

; CHECK-LABEL: copy0_inline:
; CHECK-NOT: call
; CHECK: ret
define void @copy0_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 0, i1 false)
  ret void
}

; CHECK-LABEL: copy1:
; CHECK-NOT: call
; CHECK: ret
define void @copy1(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 1, i1 false)
  ret void
}

; CHECK-LABEL: copy1_inline:
; CHECK-NOT: call
; CHECK: ret
define void @copy1_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 1, i1 false)
  ret void
}

; CHECK-LABEL: copy2:
; CHECK-NOT: call
; CHECK: ret
define void @copy2(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 2, i1 false)
  ret void
}

; CHECK-LABEL: copy2_inline:
; CHECK-NOT: call
; CHECK: ret
define void @copy2_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 2, i1 false)
  ret void
}

; CHECK-LABEL: copy6:
; CHECK-NOT: call
; CHECK: ret
define void @copy6(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 6, i1 false)
  ret void
}

; CHECK-LABEL: copy6_inline:
; CHECK-NOT: call
; CHECK: ret
define void @copy6_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 6, i1 false)
  ret void
}

; CHECK-LABEL: copy7:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy7(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 7, i1 false)
  ret void
}

; CHECK-LABEL: copy7_inline:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy7_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 7, i1 false)
  ret void
}

; CHECK-LABEL: copy10:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy10(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 10, i1 false)
  ret void
}

; CHECK-LABEL: copy10_inline:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy10_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 10, i1 false)
  ret void
}

; CHECK-LABEL: copy16:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy16(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 16, i1 false)
  ret void
}

; CHECK-LABEL: copy16_inline:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy16_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 16, i1 false)
  ret void
}

; CHECK-LABEL: copy32:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy32(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 32, i1 false)
  ret void
}

; CHECK-LABEL: copy32_inline:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy32_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 32, i1 false)
  ret void
}

; CHECK-LABEL: copy255:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy255(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 255, i1 false)
  ret void
}

; CHECK-LABEL: copy255_inline:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy255_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 255, i1 false)
  ret void
}

; CHECK-LABEL: copy256:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy256(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 256, i1 false)
  ret void
}

; CHECK-LABEL: copy256_inline:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy256_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 256, i1 false)
  ret void
}

; CHECK-LABEL: copy1023:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy1023(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 1023, i1 false)
  ret void
}

; CHECK-LABEL: copy1023_inline:
; CHECK-NOT: call
; CHECK: ldir
; CHECK: ret
define void @copy1023_inline(ptr %dst, ptr %src) minsize optsize {
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %dst, ptr %src, i16 1023, i1 false)
  ret void
}


declare void @llvm.memset.p0.i16(ptr, i8, i16, i1 immarg)

define void @fill0(ptr %dst) minsize optsize {
  call void @llvm.memset.p0.i16(ptr %dst, i8 37, i16 0, i1 false)
  ret void
}

define void @fill1(ptr %dst) minsize optsize {
  call void @llvm.memset.p0.i16(ptr %dst, i8 37, i16 1, i1 false)
  ret void
}

define void @fill2(ptr %dst) minsize optsize {
  call void @llvm.memset.p0.i16(ptr %dst, i8 37, i16 2, i1 false)
  ret void
}

define void @fill4(ptr %dst) minsize optsize {
  call void @llvm.memset.p0.i16(ptr %dst, i8 37, i16 4, i1 false)
  ret void
}

define void @fill5(ptr %dst) minsize optsize {
  call void @llvm.memset.p0.i16(ptr %dst, i8 37, i16 5, i1 false)
  ret void
}

define void @fill7(ptr %dst) minsize optsize {
  call void @llvm.memset.p0.i16(ptr %dst, i8 37, i16 7, i1 false)
  ret void
}

define void @fill10(ptr %dst) minsize optsize {
  call void @llvm.memset.p0.i16(ptr %dst, i8 37, i16 10, i1 false)
  ret void
}

define void @fill256(ptr %dst) minsize optsize {
  call void @llvm.memset.p0.i16(ptr %dst, i8 37, i16 256, i1 false)
  ret void
}
