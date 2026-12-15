; RUN: not llvm-mc -triple=z80 -mcpu=gbz80 -filetype=obj %s -o /dev/null 2>&1 | FileCheck %s
; RUN: not llvm-mc -triple=z80 -mcpu=sm83 -filetype=obj %s -o /dev/null 2>&1 | FileCheck %s

; CHECK: error: GBZ80 supports timing analysis only
ld a, (1234)

; CHECK: index registers unavailable on GBZ80
ld ix, 1234
; CHECK: condition unavailable on GBZ80
jp po, 1234
; CHECK: instruction has no GBZ80 timing
ldir
