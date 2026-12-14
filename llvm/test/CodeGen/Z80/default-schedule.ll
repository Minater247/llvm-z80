; RUN: llc -mtriple=z80 -asm-print-latency %s -o - | FileCheck %s
; RUN: llc -mtriple=z80 -mcpu=z80 -asm-print-latency %s -o - | FileCheck %s
; RUN: llc -mtriple=z80 -mcpu=z180 -asm-print-latency %s -o - | FileCheck %s --check-prefix=Z180

; CHECK-LABEL: return_byte:
; CHECK: ret {{.*}}Latency: 10
; Z180-LABEL: return_byte:
; Z180: ret
; Z180-NOT: Latency: 10

define i8 @return_byte(i8 %a) nounwind {
  ret i8 %a
}
