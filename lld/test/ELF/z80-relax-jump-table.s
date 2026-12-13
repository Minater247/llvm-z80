# REQUIRES: z80
# RUN: llvm-mc -triple=z80 -filetype=obj %s -o %t.o
# RUN: ld.lld --section-start=.table=0x4500 %t.o -o %t
# RUN: llvm-readelf -x .text %t | FileCheck %s --check-prefix=ALIGNED
# RUN: ld.lld --section-start=.table=0x4500 --no-relax %t.o -o %t
# RUN: llvm-readelf -x .text %t | FileCheck %s --check-prefix=DISABLED
# RUN: ld.lld --section-start=.table=0x4501 %t.o -o %t
# RUN: llvm-readelf -x .text %t | FileCheck %s --check-prefix=UNALIGNED
# RUN: ld.lld --section-start=.table=0x4500 --emit-relocs %t.o -o %t
# RUN: llvm-readelf -x .text %t | FileCheck %s --check-prefix=DISABLED

# Only the marked sequence may discard the scratch pair and flags.
# ALIGNED: 6926457e 24666fe9 00000000 59210045
# ALIGNED-NEXT: {{.*}} 1600197e 24666fe9 6b26457e 24666fe9
# ALIGNED-NEXT: {{.*}} 000000
# DISABLED: 59210045 1600197e 24666fe9 59210045
# DISABLED-NEXT: {{.*}} 1600197e 24666fe9 16002100 45197e24
# DISABLED-NEXT: {{.*}} 666fe9
# UNALIGNED: 59210145 1600197e 24666fe9 59210145
# UNALIGNED-NEXT: {{.*}} 1600197e 24666fe9 16002101 45197e24
# UNALIGNED-NEXT: {{.*}} 666fe9

.text
.globl _start
_start:
  .reloc .+2, R_Z80_JT16, target
  ld e, c
  ld hl, 0
  ld d, 0
  add hl, de
  ld a, (hl)
  inc h
  ld h, (hl)
  ld l, a
  jp (hl)

  ld e, c
  ld hl, target
  ld d, 0
  add hl, de
  ld a, (hl)
  inc h
  ld h, (hl)
  ld l, a
  jp (hl)

  .reloc .+3, R_Z80_JT16, target
  ld d, 0
  ld hl, 0
  add hl, de
  ld a, (hl)
  inc h
  ld h, (hl)
  ld l, a
  jp (hl)

.section .table,"a"
target:
  .space 512
