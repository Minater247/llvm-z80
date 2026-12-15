; RUN: llc -mtriple=z80 -asm-print-latency %s -o - | FileCheck %s
; RUN: llc -mtriple=z80 -mcpu=z80 -asm-print-latency %s -o - | FileCheck %s
; RUN: llc -mtriple=z80 -mcpu=z180 -asm-print-latency %s -o - | FileCheck %s --check-prefix=Z180
; RUN: llc -mtriple=z80 -mcpu=z280 -asm-print-latency %s -o - | FileCheck %s --check-prefix=Z280
; RUN: llc -mtriple=z80 -mcpu=z380 -asm-print-latency %s -o - | FileCheck %s --check-prefix=Z380
; RUN: llc -mtriple=ez80 -asm-print-latency %s -o - | FileCheck %s --check-prefix=ADL
; RUN: not llc -mtriple=z80 -mcpu=gbz80 %s -o /dev/null 2>&1 | FileCheck %s --check-prefix=GB

; CHECK-LABEL: return_byte:
; CHECK: ret {{.*}}Latency: 10
; Z180-LABEL: return_byte:
; Z180: ret {{.*}}Latency: 9
; Z280-LABEL: return_byte:
; Z280: ret {{.*}}Latency: 14
; Z380-LABEL: return_byte:
; Z380: ret {{.*}}Latency: 6
; ADL-LABEL: return_byte:
; ADL: ret {{.*}}Latency: 6
; GB: GBZ80 supports timing analysis only

define i8 @return_byte(i8 %a) nounwind {
  ret i8 %a
}
