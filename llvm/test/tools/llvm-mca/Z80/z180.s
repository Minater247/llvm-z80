; RUN: llvm-mca -mtriple=z80 -mcpu=z180 -instruction-tables %s | FileCheck %s

; CHECK:      1 3 3.00{{.*}}nop
; CHECK-NEXT: 1 6 6.00{{.*}}ld a, (bc)
; CHECK-NEXT: 1 7 7.00{{.*}}ld (de), a
; CHECK-NEXT: 1 4 4.00{{.*}}inc bc
; CHECK-NEXT: 1 7 7.00{{.*}}inc ix
; CHECK-NEXT: 1 9 9.00{{.*}}ld bc, 3
; CHECK-NEXT: 1 12 12.00{{.*}}ld iy, 89
; CHECK-NEXT: 1 14 14.00{{.*}}ld a, (ix + 2)
; CHECK-NEXT: 1 15 15.00{{.*}}ld (iy + 2), a
; CHECK-NEXT: 1 15 15.00{{.*}}ld hl, (1234)
; CHECK-NEXT: 1 16 16.00{{.*}}ld (1234), hl
; CHECK-NEXT: 1 18 18.00{{.*}}ld bc, (1234)
; CHECK-NEXT: 1 19 19.00{{.*}}ld (1234), ix
; CHECK-NEXT: 1 7 7.00{{.*}}add hl, de
; CHECK-NEXT: 1 10 10.00{{.*}}add ix, de
; CHECK-NEXT: 1 17 17.00{{.*}}mlt bc
; CHECK-NEXT: 1 8 8.00{{.*}}slp
; CHECK-NEXT: 1 7 7.00{{.*}}tst a, b
; CHECK-NEXT: 1 8 8.00{{.*}}jr z, 3
; CHECK-NEXT: 1 9 9.00{{.*}}jp z, 1234
; CHECK-NEXT: 1 9 9.00{{.*}}djnz 2
; CHECK-NEXT: 1 16 16.00{{.*}}call nz, 1234
; CHECK-NEXT: 1 10 10.00{{.*}}ret c
; CHECK-NEXT: 1 12 12.00{{.*}}ldi
; CHECK-NEXT: 1 14 14.00{{.*}}ldir
; CHECK-NEXT: 1 14 14.00{{.*}}cpir
; CHECK-NEXT: 1 14 14.00{{.*}}inir
; CHECK-NEXT: 1 14 14.00{{.*}}otdr

nop
ld a, (bc)
ld (de), a
inc bc
inc ix
ld bc, 3
ld iy, 89
ld a, (ix + 2)
ld (iy + 2), a
ld hl, (1234)
ld (1234), hl
ld bc, (1234)
ld (1234), ix
add hl, de
add ix, de
mlt bc
slp
tst a, b
jr z, 3
jp z, 1234
djnz 2
call nz, 1234
ret c
ldi
ldir
cpir
inir
otdr
