; RUN: llc -mtriple=z80 -O2 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=z80 -O2 -verify-machineinstrs -stop-after=z80-prelegalizer-combiner %s -o - | FileCheck %s --check-prefix=MIR
; RUN: llc -mtriple=ez80 -O2 -verify-machineinstrs -filetype=null %s

define i16 @read_byte(ptr %p) {
; CHECK-LABEL: read_byte:
; CHECK: rst 40
; CHECK-NOT: bit
; CHECK-NOT: and
; CHECK: jr z,
  %r = call {i8, i8} asm sideeffect "rst 40", "={@ccz},={a},{de},1,~{memory}"(ptr %p, i8 3)
  %flag = extractvalue {i8, i8} %r, 0
  %byte = extractvalue {i8, i8} %r, 1
  %ok = trunc i8 %flag to i1
  %extended = zext i8 %byte to i16
  %result = select i1 %ok, i16 %extended, i16 -1
  ret i16 %result
}

define i32 @wide_flag(i8 %a) {
; MIR-LABEL: name: wide_flag
; MIR: INLINEASM {{.*}}regdef, implicit-def $f, reguse, $a
; CHECK-LABEL: wide_flag:
; CHECK: or a
; CHECK: {{j[pr]}} {{p[eo]}},
  %r = call i32 asm "or a", "={@ccpe},{a}"(i8 %a)
  ret i32 %r
}

define void @two_flags(i8 %a, ptr %carry, ptr %nc) {
; CHECK-LABEL: two_flags:
; CHECK: cp 65
; CHECK-NOT: ccf
; CHECK-NOT: sbc
; CHECK: jr {{n?c}},
; CHECK: {{(jr|sbc)}}
  %r = call {i8, i8} asm "cp 65", "={@ccc},={@ccnc},{a}"(i8 %a)
  %c = extractvalue {i8, i8} %r, 0
  %n = extractvalue {i8, i8} %r, 1
  store i8 %c, ptr %carry
  store i8 %n, ptr %nc
  ret void
}
