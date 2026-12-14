; RUN: llc -stop-after=instruction-select -verify-machineinstrs %s -o - | FileCheck %s
; RUN: %python %S/Inputs/word-stride-cursors.py llc %s

target triple = "z80"

; CHECK-LABEL: name: integer_forward
; CHECK-COUNT-4: INC16r
define void @integer_forward(i16 %base) nounwind minsize optsize {
  %srcaddr0 = add i16 %base, 514
  %src0 = inttoptr i16 %srcaddr0 to ptr
  %dstaddr0 = add i16 %base, 1026
  %dst0 = inttoptr i16 %dstaddr0 to ptr
  %v0 = load i16, ptr %src0, align 1
  store i16 %v0, ptr %dst0, align 1
  %srcaddr1 = add i16 %base, 516
  %src1 = inttoptr i16 %srcaddr1 to ptr
  %dstaddr1 = add i16 %base, 1028
  %dst1 = inttoptr i16 %dstaddr1 to ptr
  %v1 = load i16, ptr %src1, align 1
  store i16 %v1, ptr %dst1, align 1
  ret void
}

; CHECK-LABEL: name: integer_backward
; CHECK-COUNT-4: DEC16r
define void @integer_backward(i16 %base) nounwind minsize optsize {
  %srcaddr0 = add i16 %base, 514
  %src0 = inttoptr i16 %srcaddr0 to ptr
  %dstaddr0 = add i16 %base, 1026
  %dst0 = inttoptr i16 %dstaddr0 to ptr
  %v0 = load i16, ptr %src0, align 1
  store i16 %v0, ptr %dst0, align 1
  %srcaddr1 = add i16 %base, 512
  %src1 = inttoptr i16 %srcaddr1 to ptr
  %dstaddr1 = add i16 %base, 1024
  %dst1 = inttoptr i16 %dstaddr1 to ptr
  %v1 = load i16, ptr %src1, align 1
  store i16 %v1, ptr %dst1, align 1
  ret void
}

; CHECK-LABEL: name: pointer_forward
; CHECK: LDI16
; CHECK-NEXT: LDI16
; CHECK-NEXT: [[SRC:%[0-9]+]]:r16 = COPY $hl
; CHECK-NEXT: [[DST:%[0-9]+]]:r16 = COPY $de
; CHECK-NEXT: $de = COPY [[DST]]
; CHECK-NEXT: $hl = COPY [[SRC]]
; CHECK-NEXT: LDI16
; CHECK-NEXT: LDI16
define void @pointer_forward(ptr %base) nounwind minsize optsize {
  %src0 = getelementptr i8, ptr %base, i16 514
  %dst0 = getelementptr i8, ptr %base, i16 1026
  %v0 = load i16, ptr %src0, align 1
  store i16 %v0, ptr %dst0, align 1
  %src1 = getelementptr i8, ptr %base, i16 516
  %dst1 = getelementptr i8, ptr %base, i16 1028
  %v1 = load i16, ptr %src1, align 1
  store i16 %v1, ptr %dst1, align 1
  ret void
}

; CHECK-LABEL: name: pointer_backward
; CHECK-COUNT-4: DEC16r
define void @pointer_backward(ptr %base) nounwind minsize optsize {
  %src0 = getelementptr i8, ptr %base, i16 514
  %dst0 = getelementptr i8, ptr %base, i16 1026
  %v0 = load i16, ptr %src0, align 1
  store i16 %v0, ptr %dst0, align 1
  %src1 = getelementptr i8, ptr %base, i16 512
  %dst1 = getelementptr i8, ptr %base, i16 1024
  %v1 = load i16, ptr %src1, align 1
  store i16 %v1, ptr %dst1, align 1
  ret void
}
