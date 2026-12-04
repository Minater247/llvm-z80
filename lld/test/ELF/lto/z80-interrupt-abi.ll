; REQUIRES: z80
; RUN: llvm-as %s -o %t.o
; RUN: ld.lld -e entry --z80-interrupt-abi=whole-program %t.o -o %t
; RUN: ld.lld -r --z80-interrupt-abi=default %t.o -o %t
; RUN: not ld.lld -r --z80-interrupt-abi=whole-program %t.o -o %t 2>&1 | FileCheck %s --check-prefix=FINAL
; RUN: not ld.lld -shared --z80-interrupt-abi=whole-program %t.o -o %t 2>&1 | FileCheck %s --check-prefix=FINAL
; RUN: not ld.lld --z80-interrupt-abi=other %t.o -o %t 2>&1 | FileCheck %s --check-prefix=INVALID
; RUN: not ld.lld --z80-interrupt-abi= %t.o -o %t 2>&1 | FileCheck %s --check-prefix=INVALID
; RUN: llc -filetype=obj %s -o %t.native.o
; RUN: not ld.lld -e entry --z80-interrupt-abi=whole-program %t.native.o -o %t 2>&1 | FileCheck %s --check-prefix=NATIVE
; RUN: ld.lld -e entry --z80-interrupt-abi=default %t.native.o -o %t
; NATIVE: error: --z80-interrupt-abi=whole-program requires an LTO input
; FINAL: error: --z80-interrupt-abi=whole-program requires a final executable link
; INVALID: error: unknown Z80 interrupt ABI:

target triple = "z80"
target datalayout = "e-m:e-p:16:8-p2:8:8-p3:16:8-i16:8-i24:8-i32:8-i48:8-i64:8-i96:8-f32:8-f64:8-a:8-n8:16-S8"

define void @entry() {
  ret void
}
