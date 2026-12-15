; RUN: llvm-mca -mtriple=ez80 -mcpu=ez80 -instruction-tables %s | FileCheck %s

; CHECK:      1 1 1.00{{.*}}ld a, b
; CHECK-NEXT: 1 2 2.00{{.*}}ld a, (hl)
; CHECK-NEXT: 1 4 4.00{{.*}}ld a, (ix + 2)
; CHECK-NEXT: 1 5 5.00{{.*}}ld a, (1234)
; CHECK-NEXT: 1 4 4.00{{.*}}ld hl, 12
; CHECK-NEXT: 1 5 5.00{{.*}}ld ix, 12
; CHECK-NEXT: 1 7 7.00{{.*}}ld hl, (1234)
; CHECK-NEXT: 1 8 8.00{{.*}}ld (1234), ix
; CHECK-NEXT: 1 8 8.00{{.*}}ld bc, (1234)
; CHECK-NEXT: 1 6 6.00{{.*}}ld bc, (ix + 4)
; CHECK-NEXT: 1 3 3.00{{.*}}lea hl, ix + 3
; CHECK-NEXT: 1 1 1.00{{.*}}add hl, de
; CHECK-NEXT: 1 2 2.00{{.*}}add ix, de
; CHECK-NEXT: 1 6 6.00{{.*}}mlt bc
; CHECK-NEXT: 1 3 3.00{{.*}}jr z, 3
; CHECK-NEXT: 1 5 5.00{{.*}}jp z, 1234
; CHECK-NEXT: 1 7 7.00{{.*}}call nz, 1234
; CHECK-NEXT: 1 7 7.00{{.*}}ret c
; CHECK-NEXT: 1 6 6.00{{.*}}ret
; CHECK-NEXT: 1 5 5.00{{.*}}ldi
; CHECK-NEXT: 1 3 3.00{{.*}}ldir
; CHECK-NEXT: 1 2 2.00{{.*}}stmix
; CHECK-NEXT: 1 2 2.00{{.*}}rsmix

ld a, b
ld a, (hl)
ld a, (ix + 2)
ld a, (1234)
ld hl, 12
ld ix, 12
ld hl, (1234)
ld (1234), ix
ld bc, (1234)
ld bc, (ix + 4)
lea hl, ix + 3
add hl, de
add ix, de
mlt bc
jr z, 3
jp z, 1234
call nz, 1234
ret c
ret
ldi
ldir
stmix
rsmix
