; REQUIRES: z80
; RUN: split-file %s %t
; RUN: llvm-as %t/caller.ll -o %t/caller.o
; RUN: llvm-mc -triple=z80 -filetype=obj %t/handler.s -o %t/handler.o
; RUN: ld.lld -T %t/layout.ld %t/caller.o %t/handler.o -o %t/plain
; RUN: llvm-readobj -x .text %t/plain | FileCheck %s --check-prefix=CALL
; RUN: ld.lld --gc-sections -T %t/restart.ld -T %t/layout.ld %t/caller.o %t/handler.o -o %t/rst
; RUN: llvm-readobj -x .text %t/rst | FileCheck %s --check-prefix=RST
; RUN: not ld.lld --defsym=slot=17 -T %t/restart.ld -T %t/layout.ld %t/caller.o %t/handler.o -o %t/bad 2>&1 | FileCheck %s --check-prefix=BAD
; RUN: not ld.lld -r -T %t/restart.ld %t/caller.o %t/handler.o -o %t/rel 2>&1 | FileCheck %s --check-prefix=RELOCATABLE
; RUN: opt -module-summary %t/caller.ll -o %t/thin.o
; RUN: ld.lld --thinlto-cache-dir=%t/cache -T %t/layout.ld %t/thin.o %t/handler.o -o %t/cache-call
; RUN: ld.lld --thinlto-cache-dir=%t/cache -T %t/restart.ld -T %t/layout.ld %t/thin.o %t/handler.o -o %t/cache-rst
; RUN: llvm-readobj -x .text %t/cache-call | FileCheck %s --check-prefix=CALL
; RUN: llvm-readobj -x .text %t/cache-rst | FileCheck %s --check-prefix=RST

; CALL: cd10{{ *}}003cc9
; RST: d73c{{ *}}c9
; BAD: invalid Z80 restart address
; RELOCATABLE: Z80_RST requires a fixed-address Z80 executable

;--- restart.ld
Z80_RST(service)

;--- layout.ld
ENTRY(entry)
SECTIONS {
  .handler (DEFINED(slot) ? slot : 16) : { *(.handler) }
  .text 0x100 : { *(.text*) }
  .eh_frame : { *(.eh_frame) }
}

;--- handler.s
.section .handler,"ax"
.globl service
service:
  ret

;--- caller.ll
target triple = "z80"
target datalayout = "e-m:e-p:16:8-p2:8:8-p3:16:8-i16:8-i24:8-i32:8-i48:8-i64:8-i96:8-f32:8-f64:8-a:8-n8:16-S8"
declare i8 @service()
define i8 @entry() {
  %x = notail call i8 @service()
  %y = add i8 %x, 1
  ret i8 %y
}
