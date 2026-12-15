; RUN: llc -mtriple=ez80 -verify-machineinstrs -stop-after=instruction-select %s -o - | FileCheck %s
; RUN: llc -mtriple=ez80 -verify-machineinstrs -filetype=obj %s -o /dev/null

; CHECK-LABEL: name: copy4
; CHECK: LD88rp {{.*}}load (s16) from %ir.src,
; CHECK: LD88ro {{.*}}load (s16) from %ir.src + 2,
; CHECK: LD88pr {{.*}}store (s16) into %ir.dst,
; CHECK: LD88or {{.*}}store (s16) into %ir.dst + 2,
define void @copy4(ptr %dst, ptr %src) {
  %v = load i32, ptr %src, align 1
  store i32 %v, ptr %dst, align 1
  ret void
}

; CHECK-LABEL: name: copy8
; CHECK: LD88rp {{.*}}load (s16) from %ir.src,
; CHECK: LD88ro {{.*}}load (s16) from %ir.src + 2,
; CHECK: LD88ro {{.*}}load (s16) from %ir.src + 4,
; CHECK: LD88ro {{.*}}load (s16) from %ir.src + 6,
; CHECK: LD88pr {{.*}}store (s16) into %ir.dst,
; CHECK: LD88or {{.*}}store (s16) into %ir.dst + 2,
; CHECK: LD88or {{.*}}store (s16) into %ir.dst + 4,
; CHECK: LD88or {{.*}}store (s16) into %ir.dst + 6,
define void @copy8(ptr %dst, ptr %src) {
  %v = load i64, ptr %src, align 1
  store i64 %v, ptr %dst, align 1
  ret void
}
