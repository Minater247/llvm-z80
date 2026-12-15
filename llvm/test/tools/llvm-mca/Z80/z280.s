; RUN: llvm-mca -mtriple=z80 -mcpu=z280 -instruction-tables %s | FileCheck %s

; CHECK:      1 2 2.00{{.*}}nop
; CHECK-NEXT: 1 2 2.00{{.*}}ld a, b
; CHECK-NEXT: 1 8 8.00{{.*}}ld a, (hl)
; CHECK-NEXT: 1 8 8.00{{.*}}ld (ix + 2), a
; CHECK-NEXT: 1 2 2.00{{.*}}ld ix, 1234
; CHECK-NEXT: 1 3 3.00{{.*}}inc bc
; CHECK-NEXT: 1 3 3.00{{.*}}add hl, de
; CHECK-NEXT: 1 14 14.00{{.*}}inc (hl)
; CHECK-NEXT: 1 2 2.00{{.*}}bit 3, b
; CHECK-NEXT: 1 8 8.00{{.*}}bit 3, (hl)
; CHECK-NEXT: 1 4 4.00{{.*}}jr z, 3
; CHECK-NEXT: 1 4 4.00{{.*}}jp z, 1234
; CHECK-NEXT: 1 7 7.00{{.*}}djnz 2
; CHECK-NEXT: 1 16 16.00{{.*}}call nz, 1234
; CHECK-NEXT: 1 14 14.00{{.*}}ret c
; CHECK-NEXT: 1 19 19.00{{.*}}ldi
; CHECK-NEXT: 1 19 19.00{{.*}}ldir
; CHECK-NEXT: 1 13 13.00{{.*}}cpir

nop
ld a, b
ld a, (hl)
ld (ix + 2), a
ld ix, 1234
inc bc
add hl, de
inc (hl)
bit 3, b
bit 3, (hl)
jr z, 3
jp z, 1234
djnz 2
call nz, 1234
ret c
ldi
ldir
cpir
