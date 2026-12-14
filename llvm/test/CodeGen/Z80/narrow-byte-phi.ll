; RUN: llc -stop-after=z80-postlegalizer-combiner -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=ASM

target triple = "z80"

; CHECK-LABEL: name: walk
; CHECK: [[INDEX:%[0-9]+]]:_(s8) = G_PHI {{.*}}, [[NEXT:%[0-9]+]](s8),
; CHECK: G_STORE
; CHECK: [[ONE:%[0-9]+]]:_(s8) = G_ADD [[INDEX]],
; CHECK: G_STORE
; CHECK: [[NEXT]]:_(s8) = G_ADD [[ONE]],
; ASM-LABEL: walk:
; ASM: ld (hl), 0
; ASM-NEXT: inc l
; ASM-NEXT: ld (hl), 0
; ASM: inc l

define void @walk(i8 %start, i8 %count) optsize minsize {
entry:
  %init = zext i8 %start to i16
  br label %loop

loop:
  %idx = phi i16 [ %init, %entry ], [ %next, %loop ]
  %n = phi i8 [ %count, %entry ], [ %dec, %loop ]
  %p0 = getelementptr i8, ptr inttoptr (i16 768 to ptr), i16 %idx
  store volatile i8 0, ptr %p0
  %one = add i16 %idx, 1
  %addr = or i16 %one, 768
  %p1 = inttoptr i16 %addr to ptr
  store volatile i8 0, ptr %p1
  %two = add i16 %idx, 2
  %next = and i16 %two, 255
  %dec = add i8 %n, -1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; CHECK-LABEL: name: wide_use
; CHECK: [[WORD:%[0-9]+]]:_(s16) = G_PHI
; CHECK: G_STORE [[WORD]](s16)
; CHECK: G_TRUNC [[WORD]](s16)

define void @wide_use(i8 %start, ptr %out) {
entry:
  %init = sext i8 %start to i16
  br label %loop

loop:
  %idx = phi i16 [ %init, %entry ], [ %next, %loop ]
  store volatile i16 %idx, ptr %out
  %byte = trunc i16 %idx to i8
  %inc = add i8 %byte, 1
  %next = zext i8 %inc to i16
  %done = icmp eq i8 %inc, 0
  br i1 %done, label %exit, label %loop

exit:
  ret void
}
