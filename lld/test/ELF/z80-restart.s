# REQUIRES: z80
# RUN: llvm-mc -triple=z80 -filetype=obj %s -o %t.o
# RUN: llvm-readobj -r %t.o | FileCheck %s --check-prefix=RELOC
# RUN: ld.lld -r %t.o -o %t.rel
# RUN: ld.lld --defsym=slot=0x30 -Ttext=0 %t.rel -o %t
# RUN: llvm-readobj -x .text %t | FileCheck %s --check-prefix=BYTES
# RUN: not ld.lld --defsym=slot=0x40 -Ttext=0 %t.o -o %t.bad 2>&1 | FileCheck %s --check-prefix=BAD

# RELOC: R_Z80_RST slot
# RELOC: R_Z80_RST slot 0x8
# BYTES: f7ffc7
# BAD: invalid Z80 restart address

.globl _start
_start:
  rst slot
  rst slot + 8
  rst 0
