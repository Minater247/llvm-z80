; RUN: %python %S/Inputs/dispatch-fields.py llc %s %t.dir
; RUN: llc -verify-machineinstrs -mattr=+relax %t.dir/dispatch.ll -o %t.relax.s
; RUN: llvm-mc -triple=z80 -filetype=obj %t.relax.s -o %t.relax.o
; RUN: llvm-readobj -r %t.relax.o | FileCheck %s --check-prefix=RELAX
; RUN: llc -verify-machineinstrs -mattr=+relax -filetype=obj %t.dir/dispatch.ll -o %t.direct.o
; RUN: llvm-readobj -r %t.direct.o | FileCheck %s --check-prefix=RELAX
; RUN: llc -verify-machineinstrs -filetype=obj %t.dir/dispatch.ll -o %t.o
; RUN: llvm-readobj -S -r %t.o | FileCheck %s --check-prefix=OBJ
; RUN: llvm-mc -triple=z80 -filetype=obj %t.dir/z80-False-True.s -o %t.mc.o
; RUN: llvm-readobj -S -r %t.mc.o | FileCheck %s --check-prefix=OBJ
; RUN: llc -run-pass=instruction-select -verify-machineinstrs %t.dir/byte.mir -o - | FileCheck %s --check-prefix=BYTE
; RUN: llc -run-pass=instruction-select -verify-machineinstrs -z80-align-byte-jump-tables %t.dir/byte.mir -o - | FileCheck %s --check-prefix=PAGE
;
; RELAX: R_Z80_JT16 .LJTI
; RELAX-NOT: R_Z80_JT16
; RELAX: R_Z80_BYTE1 .rodata.jumptable
;
; BYTE: ADD8ar $l
; BYTE: ADC8ar $h
; BYTE: SUB8ar $l
; BYTE: $h = INC8r $h
; BYTE: JP16r $hl
;
; PAGE: $l = COPY
; PAGE-NEXT: $h = LD8ri %jump-table.0
; PAGE-NEXT: $a = LD8ap $hl
; PAGE-NEXT: $h = INC8r $h
; PAGE: JP16r $hl
;
; OBJ: Name: .rodata.jumptable
; OBJ: AddressAlignment: 256
; OBJ: R_Z80_BYTE1 .rodata.jumptable 0x[[#%X,TABLEPAGE:]]00
; OBJ: 0x[[#%X,BASE:]] R_Z80_BYTE0 .text [[FIRST:0x[0-9A-F]+]]
; OBJ: 0x[[#BASE+255]] R_Z80_BYTE0 .text [[LAST:0x[0-9A-F]+]]
; OBJ-NEXT: 0x[[#BASE+256]] R_Z80_BYTE1 .text [[FIRST]]
; OBJ: 0x[[#BASE+511]] R_Z80_BYTE1 .text [[LAST]]
; OBJ: 0x[[#TABLEPAGE]]00 R_Z80_BYTE0 .text [[LOW:0x[0-9A-F]+]]
; OBJ: 0x[[#TABLEPAGE+1]]00 R_Z80_BYTE1 .text [[LOW]]
; OBJ: 0x[[#TABLEPAGE+1]]FF R_Z80_BYTE1 .text

target triple = "z80"

; The raw byte is used in every handler, while decoded fields are shared by
; subsets of the switch destinations. Repeated edges name the same handler.
define i8 @dispatch(i8 %command) minsize optsize {
entry:
  %group = lshr i8 %command, 5
  %low = and i8 %command, 3
  %shift = lshr i8 %command, 2
  %port = and i8 %shift, 1
  switch i8 %group, label %other [
    i8 0, label %a
    i8 1, label %a
    i8 2, label %b
    i8 3, label %c
    i8 4, label %d
    i8 5, label %e
    i8 6, label %f
  ]
a:
  %ra = add i8 %command, %low
  ret i8 %ra
b:
  %rb = sub i8 %command, %low
  ret i8 %rb
c:
  %rc = xor i8 %command, %low
  ret i8 %rc
d:
  %rd = add i8 %command, %port
  ret i8 %rd
e:
  %re = sub i8 %command, %port
  ret i8 %re
f:
  %rf = xor i8 %command, %port
  ret i8 %rf
other:
  ret i8 %command
}

; A ladder of branches shares fields between distant handlers. Decode them
; after rejecting commands that do not consume them.
define i8 @branch_dispatch(i8 %command) minsize optsize {
entry:
  %shift = lshr i8 %command, 4
  %channel = and i8 %shift, 3
  %low = and i8 %command, 7
  %small = icmp ult i8 %command, 16
  br i1 %small, label %raw, label %second
raw:
  ret i8 %command
second:
  %medium = icmp ult i8 %command, 64
  br i1 %medium, label %a, label %third
a:
  %ra = add i8 %command, %channel
  ret i8 %ra
third:
  %large = icmp ult i8 %command, 128
  br i1 %large, label %b, label %fourth
b:
  %rb = sub i8 %command, %channel
  ret i8 %rb
fourth:
  %high = icmp ult i8 %command, 192
  br i1 %high, label %c, label %d
c:
  %rc = add i8 %command, %low
  ret i8 %rc
d:
  %rd = xor i8 %command, %low
  ret i8 %rd
}

; RUN: llc -stop-before=ir-translator %s -o - | FileCheck %s

; Only groups 4 and 5 reach the pair. Groups 8 and 11 differ from 9
; in different bits, so neither bit alone identifies group 9.
; CHECK-LABEL: define i8 @split(
; CHECK: pair:
; CHECK: [[BIT:%.*]] = and i8 %command, 16
; CHECK-NEXT: icmp ne i8 [[BIT]], 0
; CHECK: triple:
; CHECK: [[GROUP:%.*]] = and i8 %command, -16
; CHECK-NEXT: icmp eq i8 [[GROUP]], -112
; CHECK: [[UPPER:%.*]] = and i8 %command, 32
; CHECK-NEXT: icmp ne i8 [[UPPER]], 0
define i8 @split(i8 %command) minsize optsize {
entry:
  %group = lshr i8 %command, 4
  switch i8 %group, label %other [
    i8 4, label %pair
    i8 5, label %pair
    i8 8, label %triple
    i8 9, label %triple
    i8 11, label %triple
  ]
pair:
  %five = icmp eq i8 %group, 5
  %p = select i1 %five, i8 %command, i8 1
  ret i8 %p
triple:
  %nine = icmp eq i8 %group, 9
  %eleven = icmp eq i8 %group, 11
  %rest = select i1 %eleven, i8 3, i8 2
  %t = select i1 %nine, i8 %command, i8 %rest
  ret i8 %t
other:
  ret i8 0
}
