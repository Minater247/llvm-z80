; RUN: llvm-mca -mtriple=z80 -mcpu=z80 -instruction-tables %s | FileCheck %s

; CHECK:      1 4 4.00{{.*}}ld a, b
; CHECK-NEXT: 1 7 7.00{{.*}}ld a, (hl)
; CHECK-NEXT: 1 19 19.00{{.*}}ld a, (ix)
; CHECK-NEXT: 1 19 19.00{{.*}}ld a, (ix + 2)
; CHECK-NEXT: 1 10 10.00{{.*}}ld hl, 12
; CHECK-NEXT: 1 14 14.00{{.*}}ld iy, 89
; CHECK-NEXT: 1 13 13.00{{.*}}ld a, (1234)
; CHECK-NEXT: 1 16 16.00{{.*}}ld hl, (1234)
; CHECK-NEXT: 1 20 20.00{{.*}}ld bc, (1234)
; CHECK-NEXT: 1 20 20.00{{.*}}ld (1234), iy
; CHECK-NEXT: 1 4 4.00{{.*}}add a, b
; CHECK-NEXT: 1 8 8.00{{.*}}add a, iyl
; CHECK-NEXT: 1 11 11.00{{.*}}add hl, de
; CHECK-NEXT: 1 15 15.00{{.*}}add ix, de
; CHECK-NEXT: 1 4 4.00{{.*}}exx
; CHECK-NEXT: 1 23 23.00{{.*}}ex (sp), iy
; CHECK-NEXT: 1 12 12.00{{.*}}jr z, 3
; CHECK-NEXT: 1 13 13.00{{.*}}djnz 2
; CHECK-NEXT: 1 17 17.00{{.*}}call nz, 1234
; CHECK-NEXT: 1 11 11.00{{.*}}ret c
; CHECK-NEXT: 1 16 16.00{{.*}}ldi
; CHECK-NEXT: 1 21 21.00{{.*}}ldir
; CHECK-NEXT: 1 21 21.00{{.*}}cpir
; CHECK-NEXT: 1 21 21.00{{.*}}inir
; CHECK-NEXT: 1 21 21.00{{.*}}otdr
; CHECK-NEXT: 1 23 23.00{{.*}}rlc (ix + 5), b
; CHECK-NEXT: 1 23 23.00{{.*}}res 2, (iy + 3), c
ld a, b
ld a, (hl)
ld a, (ix)
ld a, (ix + 2)
ld hl, 12
ld iy, 89
ld a, (1234)
ld hl, (1234)
ld bc, (1234)
ld (1234), iy
add a, b
add a, iyl
add hl, de
add ix, de
exx
ex (sp), iy
jr z, 3
djnz 2
call nz, 1234
ret c
ldi
ldir
cpir
inir
otdr
rlc (ix + 5), b
res 2, (iy + 3), c
