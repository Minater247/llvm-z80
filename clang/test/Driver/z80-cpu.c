// REQUIRES: z80-registered-target
// RUN: %clang --target=z80 -mcpu=z80 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=Z80
// RUN: %clang --target=z80 -march=z180 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=Z180
// RUN: %clang --target=z80 -march=z180 -mcpu=z280 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=Z280
// RUN: %clang --target=z80 -mcpu=z380 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=Z380
// RUN: %clang --target=ez80 -mcpu=ez80 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=EZ80

// Z80: "target-cpu"="z80"
// Z180: "target-cpu"="z180"
// Z280: "target-cpu"="z280"
// Z380: "target-cpu"="z380"
// EZ80: "target-cpu"="ez80"
unsigned char value(unsigned char x) { return x; }
