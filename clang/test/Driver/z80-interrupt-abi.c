// REQUIRES: z80-registered-target, lld
// RUN: %clang --target=z80 -Oz -flto -fno-inline-functions -malternate-registers -minterrupt-abi=whole-program -c %s -o %t.o
// RUN: %clang --target=z80 -flto -nostdlib -Wl,-e,entry,--lto-emit-asm %t.o -o %t
// RUN: FileCheck %s --check-prefix=DEFAULT < %t.lto.s
// RUN: %clang --target=z80 -flto -nostdlib -minterrupt-abi=whole-program -Wl,-e,entry,--lto-emit-asm %t.o -o %t
// RUN: FileCheck %s --check-prefix=WHOLE < %t.lto.s
// RUN: %clang --target=z80 -flto -nostdlib -minterrupt-abi=whole-program -minterrupt-abi=default -Wl,-e,entry,--lto-emit-asm %t.o -o %t
// RUN: FileCheck %s --check-prefix=DEFAULT < %t.lto.s
// RUN: %clang --target=z80 -flto -Oz -fno-inline-functions -mno-alternate-registers -minterrupt-abi=whole-program -Wl,-e,entry,--lto-emit-asm -nostdlib %s -o %t
// RUN: FileCheck %s --check-prefix=RESERVED --implicit-check-not=exx < %t.lto.s
// RUN: echo 'SECTIONS { .write_pair : { *(.text.write_pair) } }' > %t.ld
// RUN: %clang --target=z80 -Oz -flto=thin -fno-inline-functions -malternate-registers -c %s -o %t.thin.o
// RUN: %clang --target=z80 -flto=thin -nostdlib -Wl,-e,entry,-T,%t.ld,--thinlto-cache-dir=%t.cache %t.thin.o -o %t
// RUN: llvm-readobj --hex-dump=.write_pair %t | FileCheck %s --check-prefix=THIN-DEFAULT
// RUN: %clang --target=z80 -flto=thin -nostdlib -minterrupt-abi=whole-program -Wl,-e,entry,-T,%t.ld,--thinlto-cache-dir=%t.cache %t.thin.o -o %t
// RUN: llvm-readobj --hex-dump=.write_pair %t | FileCheck %s --check-prefix=THIN-WHOLE
// RUN: %clang --target=z80 -flto=thin -nostdlib -Wl,-e,entry,-T,%t.ld,--thinlto-cache-dir=%t.cache %t.thin.o -o %t
// RUN: llvm-readobj --hex-dump=.write_pair %t | FileCheck %s --check-prefix=THIN-DEFAULT
// RUN: %clang --target=ez80 -### -flto -minterrupt-abi=whole-program -nostdlib %t.o 2>&1 | FileCheck %s --check-prefix=LINK
// RUN: not %clang --target=z80 -minterrupt-abi=other -fsyntax-only %s 2>&1 | FileCheck %s --check-prefix=INVALID
// RUN: not %clang --target=i386-unknown-elf -minterrupt-abi=default -fsyntax-only %s 2>&1 | FileCheck %s --check-prefix=TARGET

// DEFAULT-LABEL: write_pair:
// DEFAULT: exx
// DEFAULT-NEXT: di
// WHOLE-LABEL: write_pair:
// WHOLE: di
// WHOLE-NEXT: exx
// WHOLE: ei
// WHOLE: exx
// WHOLE-NEXT: ret
// RESERVED-LABEL: write_pair:
// RESERVED: di
// RESERVED: ei
// THIN-DEFAULT: {{^0x[0-9a-f]+}} d9f3
// THIN-WHOLE: {{^0x[0-9a-f]+}} f3d9
// LINK: "--z80-interrupt-abi=whole-program"
// INVALID: error: invalid value 'other' in '-minterrupt-abi=other'
// TARGET: error: unsupported option '-minterrupt-abi=' for target

static void write_pair(void) {
  volatile unsigned char *port = (volatile unsigned char *)0x1234;
  __asm__ volatile("di" ::: "memory");
  *port = 1;
  *port = 2;
  __asm__ volatile("ei" ::: "memory");
}

void entry(void) {
  write_pair();
  write_pair();
  write_pair();
  write_pair();
}
