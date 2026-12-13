; RUN: llc -verify-machineinstrs -stop-after=legalizer %s -o - | FileCheck %s
; RUN: %python %S/Inputs/variable-memcpy.py llc %s %t.dir
target triple = "z80"

declare void @llvm.memcpy.p0.p0.i16(ptr, ptr, i16, i1 immarg)

define i16 @ends(i16 %source, i16 %dest, i16 %length) nounwind minsize optsize {
  %s = inttoptr i16 %source to ptr
  %d = inttoptr i16 %dest to ptr
  call void @llvm.memcpy.p0.p0.i16(ptr %d, ptr %s, i16 %length, i1 false)
  %se = add i16 %source, %length
  %de = add i16 %dest, %length
  %result = xor i16 %se, %de
  ret i16 %result
}

define i16 @copy(i16 %length) nounwind minsize optsize {
  call void @llvm.memcpy.p0.p0.i16(ptr inttoptr (i16 32768 to ptr),
                                  ptr inttoptr (i16 8192 to ptr),
                                  i16 %length, i1 false)
  ret i16 %length
}

define i8 @choose(i16 %length, i8 %condition) nounwind minsize optsize {
  %test = icmp eq i8 %condition, 0
  br i1 %test, label %copy, label %skip
copy:
  call void @llvm.memcpy.p0.p0.i16(ptr inttoptr (i16 32768 to ptr),
                                  ptr inttoptr (i16 8192 to ptr),
                                  i16 %length, i1 false)
  br label %exit
skip:
  br label %exit
exit:
  %result = phi i8 [ 23, %copy ], [ 41, %skip ]
  ret i8 %result
}

; CHECK-LABEL: name: field
; CHECK: G_BRCOND
; CHECK-NOT: G_BRCOND
; CHECK: LDIR16
define i16 @field(i8 %token) nounwind minsize optsize {
  %small = icmp ult i8 %token, 32
  br i1 %small, label %skip, label %copy

copy:
  %n = lshr i8 %token, 5
  %length = zext i8 %n to i16
  call void @llvm.memcpy.p0.p0.i16(ptr inttoptr (i16 32768 to ptr),
                                  ptr inttoptr (i16 8192 to ptr),
                                  i16 %length, i1 false)
  %end = add i16 %length, 8192
  ret i16 %end

skip:
  ret i16 0
}

; CHECK-LABEL: name: checked_field
; CHECK: G_BRCOND
; CHECK-NOT: G_BRCOND
; CHECK: LDIR16
define i16 @checked_field(i8 %token) nounwind minsize optsize {
  %n = lshr i8 %token, 5
  %small = icmp eq i8 %n, 0
  br i1 %small, label %skip, label %copy

copy:
  %length = zext i8 %n to i16
  call void @llvm.memcpy.p0.p0.i16(ptr inttoptr (i16 32768 to ptr),
                                  ptr inttoptr (i16 8192 to ptr),
                                  i16 %length, i1 false)
  %end = add i16 %length, 8192
  ret i16 %end

skip:
  ret i16 0
}

; CHECK-LABEL: name: maybe_empty
; CHECK: G_BRCOND
; CHECK: G_BRCOND
; CHECK: LDIR16
define i16 @maybe_empty(i8 %token) nounwind minsize optsize {
  %small = icmp ult i8 %token, 31
  br i1 %small, label %skip, label %copy

copy:
  %n = lshr i8 %token, 5
  %length = zext i8 %n to i16
  call void @llvm.memcpy.p0.p0.i16(ptr inttoptr (i16 32768 to ptr),
                                  ptr inttoptr (i16 8192 to ptr),
                                  i16 %length, i1 false)
  %end = add i16 %length, 8192
  ret i16 %end

skip:
  ret i16 0
}

; CHECK-LABEL: name: guarded_end
; CHECK: G_BRCOND
; CHECK-NOT: G_BRCOND
; CHECK: LDIR16
; CHECK-NEXT: {{.*}}COPY $hl
; CHECK-NOT: G_PHI
; CHECK-NOT: G_ADD
; CHECK: RET16
define i16 @guarded_end(i16 %source, i16 %length) nounwind minsize optsize {
  %nonzero = icmp ne i16 %length, 0
  br i1 %nonzero, label %copy, label %skip

copy:
  %s = inttoptr i16 %source to ptr
  call void @llvm.memcpy.p0.p0.i16(ptr inttoptr (i16 32768 to ptr), ptr %s,
                                  i16 %length, i1 false)
  %end = add i16 %source, %length
  ret i16 %end

skip:
  ret i16 %source
}
