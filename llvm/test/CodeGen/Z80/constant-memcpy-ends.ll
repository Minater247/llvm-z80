; RUN: llc -verify-machineinstrs -stop-after=legalizer %s -o - | FileCheck %s --check-prefix=LEGAL
; RUN: llc -mtriple=ez80 -verify-machineinstrs %s -o /dev/null
; RUN: %python %S/Inputs/constant-memcpy-ends.py llc %s
;
; Constant copies produce both end addresses before subsequent clobbers.
target triple = "z80"
declare void @llvm.memcpy.p0.p0.i16(ptr, ptr, i16, i1 immarg)

; LEGAL-LABEL: name: integer_ends
; LEGAL: LDIR16
; LEGAL-NEXT: {{%[0-9]+}}:_(s16) = COPY $hl
; LEGAL-NEXT: {{%[0-9]+}}:_(s16) = COPY $de
define i16 @integer_ends(i16 %src, i16 %dst) {
  %s = inttoptr i16 %src to ptr
  %d = inttoptr i16 %dst to ptr
  call void @llvm.memcpy.p0.p0.i16(ptr %d, ptr %s, i16 10, i1 false)
  %se = add i16 %src, 10
  %de = add i16 10, %dst
  %result = xor i16 %se, %de
  ret i16 %result
}

define i16 @pointer_ends(ptr %src, ptr %dst) {
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 10, i1 false)
  %s = getelementptr i8, ptr %src, i16 10
  %d = getelementptr i8, ptr %dst, i16 10
  %se = ptrtoint ptr %s to i16
  %de = ptrtoint ptr %d to i16
  %result = xor i16 %se, %de
  ret i16 %result
}

define i16 @short_ends(i16 %src, i16 %dst) {
  %s = inttoptr i16 %src to ptr
  %d = inttoptr i16 %dst to ptr
  call void @llvm.memcpy.inline.p0.p0.i16(ptr %d, ptr %s, i16 4, i1 false)
  %se = add i16 %src, 4
  %de = add i16 %dst, 4
  %result = xor i16 %se, %de
  ret i16 %result
}

declare void @opaque()
define i16 @ends_call(i16 %src, i16 %dst) {
  %s = inttoptr i16 %src to ptr
  %d = inttoptr i16 %dst to ptr
  call void @llvm.memcpy.p0.p0.i16(ptr %d, ptr %s, i16 10, i1 false)
  call void @opaque()
  %se = add i16 %src, 10
  %de = add i16 %dst, 10
  %result = xor i16 %se, %de
  ret i16 %result
}

; LEGAL-LABEL: name: offset_ends
; LEGAL: LDIR16
; LEGAL-NEXT: {{%[0-9]+}}:_(p0) = COPY $hl
; LEGAL-NEXT: {{%[0-9]+}}:_(p0) = COPY $de
define i16 @offset_ends(ptr %src, ptr %dst) {
  %s = getelementptr i8, ptr %src, i16 1
  %d = getelementptr i8, ptr %dst, i16 -2
  call void @llvm.memcpy.p0.p0.i16(ptr %d, ptr %s, i16 10, i1 false)
  %se = getelementptr i8, ptr %src, i16 11
  %de = getelementptr i8, ptr %dst, i16 8
  %is = ptrtoint ptr %se to i16
  %id = ptrtoint ptr %de to i16
  %result = xor i16 %is, %id
  ret i16 %result
}

; LEGAL-LABEL: name: different_end
; LEGAL: LDIR16
; LEGAL-NOT: COPY $hl
; LEGAL: G_PTR_ADD
define ptr @different_end(ptr %src, ptr %dst) {
  %s = getelementptr i8, ptr %src, i16 1
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %s, i16 10, i1 false)
  %se = getelementptr i8, ptr %src, i16 10
  ret ptr %se
}
