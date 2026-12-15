; RUN: llvm-mca -mtriple=z80 -mcpu=gbz80 -instruction-tables %s | FileCheck %s
; RUN: llvm-mca -mtriple=z80 -mcpu=sm83 -instruction-tables %s | FileCheck %s

; CHECK:      1 4 4.00{{.*}}nop
; CHECK-NEXT: 1 4 4.00{{.*}}ld a, b
; CHECK-NEXT: 1 8 8.00{{.*}}ld a, (hl)
; CHECK-NEXT: 1 8 8.00{{.*}}ld (de), a
; CHECK-NEXT: 1 12 12.00{{.*}}ld bc, 1234
; CHECK-NEXT: 1 8 8.00{{.*}}inc bc
; CHECK-NEXT: 1 12 12.00{{.*}}inc (hl)
; CHECK-NEXT: 1 8 8.00{{.*}}add hl, de
; CHECK-NEXT: 1 8 8.00{{.*}}bit 3, b
; CHECK-NEXT: 1 12 12.00{{.*}}bit 3, (hl)
; CHECK-NEXT: 1 16 16.00{{.*}}set 3, (hl)
; CHECK-NEXT: 1 12 12.00{{.*}}jr z, 3
; CHECK-NEXT: 1 16 16.00{{.*}}jp z, 1234
; CHECK-NEXT: 1 24 24.00{{.*}}call nz, 1234
; CHECK-NEXT: 1 20 20.00{{.*}}ret c
; CHECK-NEXT: 1 16 16.00{{.*}}ret

nop
ld a, b
ld a, (hl)
ld (de), a
ld bc, 1234
inc bc
inc (hl)
add hl, de
bit 3, b
bit 3, (hl)
set 3, (hl)
jr z, 3
jp z, 1234
call nz, 1234
ret c
ret
