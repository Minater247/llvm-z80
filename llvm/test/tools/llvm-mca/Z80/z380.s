; RUN: llvm-mca -mtriple=z80 -mcpu=z380 -instruction-tables %s | FileCheck %s

; CHECK:      1 2 2.00{{.*}}nop
; CHECK-NEXT: 1 2 2.00{{.*}}inc a
; CHECK-NEXT: 1 3 3.00{{.*}}inc b
; CHECK-NEXT: 1 2 2.00{{.*}}inc ixh
; CHECK-NEXT: 1 2 2.00{{.*}}ld a, b
; CHECK-NEXT: 1 6 6.00{{.*}}ld a, (bc)
; CHECK-NEXT: 1 4 4.00{{.*}}ld (de), a
; CHECK-NEXT: 1 8 8.00{{.*}}ld a, (ix + 2)
; CHECK-NEXT: 1 6 6.00{{.*}}ld (ix + 2), b
; CHECK-NEXT: 1 2 2.00{{.*}}ld hl, 1234
; CHECK-NEXT: 1 7 7.00{{.*}}ld bc, (1234)
; CHECK-NEXT: 1 5 5.00{{.*}}ld (1234), iy
; CHECK-NEXT: 1 6 6.00{{.*}}pop hl
; CHECK-NEXT: 1 5 5.00{{.*}}pop ix
; CHECK-NEXT: 1 2 2.00{{.*}}add hl, de
; CHECK-NEXT: 1 7 7.00{{.*}}mlt bc
; CHECK-NEXT: 1 2 2.00{{.*}}bit 3, b
; CHECK-NEXT: 1 6 6.00{{.*}}res 3, (hl)
; CHECK-NEXT: 1 8 8.00{{.*}}set 3, (ix + 2)
; CHECK-NEXT: 1 7 7.00{{.*}}in b, (c)
; CHECK-NEXT: 1 2 2.00{{.*}}jr z, 3
; CHECK-NEXT: 1 4 4.00{{.*}}djnz 2
; CHECK-NEXT: 1 5 5.00{{.*}}call nz, 1234
; CHECK-NEXT: 1 6 6.00{{.*}}ret c
; CHECK-NEXT: 1 8 8.00{{.*}}ldi
; CHECK-NEXT: 1 8 8.00{{.*}}ldir
; CHECK-NEXT: 1 7 7.00{{.*}}cpir

nop
inc a
inc b
inc ixh
ld a, b
ld a, (bc)
ld (de), a
ld a, (ix + 2)
ld (ix + 2), b
ld hl, 1234
ld bc, (1234)
ld (1234), iy
pop hl
pop ix
add hl, de
mlt bc
bit 3, b
res 3, (hl)
set 3, (ix + 2)
in b, (c)
jr z, 3
djnz 2
call nz, 1234
ret c
ldi
ldir
cpir
