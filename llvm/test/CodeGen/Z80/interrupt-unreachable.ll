; RUN: llc -enable-ipra=true -mattr=+whole-program-interrupt-abi -verify-machineinstrs %s -o - | FileCheck %s --implicit-check-not=unused
target triple = "z80"

; IPRA leaves unreachable local functions without a machine body.
define internal void @unused() {
  ret void
}

; CHECK-LABEL: entry:
; CHECK: ret
define void @entry() {
  ret void
}
