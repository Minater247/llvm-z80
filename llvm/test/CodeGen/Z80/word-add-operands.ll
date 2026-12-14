; RUN: llc -O2 -verify-machineinstrs -stop-after=z80-register-opt %s -o - | FileCheck %s --check-prefix=MIR
; RUN: llc -O2 -verify-machineinstrs %s -o %t.s
; RUN: FileCheck %s < %t.s
; RUN: %python %S/Inputs/word-add-operands.py %t.s

target triple = "z80"

; CHECK-LABEL: offset:
; CHECK: ld hl, 200
; CHECK-NEXT: add hl, de
; CHECK-NEXT: ret
define i16 @offset(i16 %x) {
  %sum = add i16 %x, 200
  ret i16 %sum
}

; CHECK-LABEL: read_sum:
; CHECK: ld hl, (200)
; CHECK-NEXT: add hl, de
; CHECK-NEXT: ret
define i16 @read_sum(i16 %x) {
  %y = load volatile i16, ptr inttoptr (i16 200 to ptr)
  %sum = add i16 %x, %y
  ret i16 %sum
}

; The loaded word remains live after the addition.
; MIR-LABEL: name: reuse
; MIR: [[ARG:%[0-9]+]]:r16 = COPY $de
; MIR: [[LOAD:%[0-9]+]]:o16 = LD16rm 200
; MIR: ADD16rr [[ARG]], [[LOAD]]
define i16 @reuse(i16 %x) {
  %y = load volatile i16, ptr inttoptr (i16 200 to ptr)
  %sum = add i16 %x, %y
  store volatile i16 %sum, ptr inttoptr (i16 202 to ptr)
  ret i16 %y
}

; The back edge can reuse the register holding the sum.
; MIR-LABEL: name: count
; MIR: [[CUR:%[0-9]+]]:r16 = PHI
; MIR: [[STEP:%[0-9]+]]:o16 = LD16rm 200
; MIR: ADD16rr [[CUR]], [[STEP]]
define i16 @count(i16 %x) {
entry:
  br label %loop

loop:
  %p = phi i16 [ %x, %entry ], [ %next, %loop ]
  %step = load volatile i16, ptr inttoptr (i16 200 to ptr)
  %next = add i16 %p, %step
  %done = icmp eq i16 %next, 0
  br i1 %done, label %exit, label %loop

exit:
  ret i16 %next
}

; The subtraction needs the sum in BC or DE. Keeping the argument as
; the tied input lets DE hold both the argument and the sum.
; CHECK-LABEL: difference:
; CHECK-NOT: ld c, e
; CHECK: ld bc, (200)
; CHECK: add hl, bc
; CHECK: sbc hl, de
define i16 @difference(i16 %x) {
  %y = load volatile i16, ptr inttoptr (i16 200 to ptr)
  %sum = add i16 %x, %y
  %extra = load volatile i16, ptr inttoptr (i16 204 to ptr)
  %next = add i16 %sum, %extra
  %result = sub i16 1024, %next
  ret i16 %result
}
