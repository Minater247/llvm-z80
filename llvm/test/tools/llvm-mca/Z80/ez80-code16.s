; RUN: llvm-mca -mtriple=z80 -mcpu=ez80 -instruction-tables %s | FileCheck %s

; CHECK:      1 4 4.00{{.*}}ld a, (1234)
; CHECK-NEXT: 1 3 3.00{{.*}}ld hl, 12
; CHECK-NEXT: 1 4 4.00{{.*}}ld ix, 12
; CHECK-NEXT: 1 5 5.00{{.*}}ld hl, (1234)
; CHECK-NEXT: 1 6 6.00{{.*}}ld (1234), ix
; CHECK-NEXT: 1 6 6.00{{.*}}ld bc, (1234)
; CHECK-NEXT: 1 5 5.00{{.*}}ld bc, (ix + 4)
; CHECK-NEXT: 1 2 2.00{{.*}}inc ix
; CHECK-NEXT: 1 4 4.00{{.*}}push ix
; CHECK-NEXT: 1 4 4.00{{.*}}jp z, 1234
; CHECK-NEXT: 1 6 6.00{{.*}}call nz, 1234
; CHECK-NEXT: 1 6 6.00{{.*}}ret c
; CHECK-NEXT: 1 5 5.00{{.*}}ret
; CHECK-NEXT: 1 5 5.00{{.*}}ldi
; CHECK-NEXT: 1 3 3.00{{.*}}ldir

ld a, (1234)
ld hl, 12
ld ix, 12
ld hl, (1234)
ld (1234), ix
ld bc, (1234)
ld bc, (ix + 4)
inc ix
push ix
jp z, 1234
call nz, 1234
ret c
ret
ldi
ldir
