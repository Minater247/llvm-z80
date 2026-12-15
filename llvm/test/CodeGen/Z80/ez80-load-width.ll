; RUN: llc -mtriple=ez80 -verify-machineinstrs -stop-after=instruction-select %s -o - | FileCheck %s
; RUN: llc -mtriple=ez80 -verify-machineinstrs -filetype=obj %s -o /dev/null

@table = external global [4 x i8]

; CHECK-LABEL: name: word
; CHECK: LD88rp {{.*}}load (s16) from %ir.src
define i16 @word(ptr %src) {
  %v = load i16, ptr %src, align 1
  ret i16 %v
}

; CHECK-LABEL: name: in_bounds
; CHECK: LD24rp {{.*}}load (s24) from %ir.ptr
define i16 @in_bounds() {
  %ptr = getelementptr i8, ptr @table, i24 1
  %v = load i16, ptr %ptr, align 1
  ret i16 %v
}

; CHECK-LABEL: name: edge
; CHECK: LD88rp {{.*}}load (s16) from %ir.ptr
define i16 @edge() {
  %ptr = getelementptr i8, ptr @table, i24 2
  %v = load i16, ptr %ptr, align 1
  ret i16 %v
}

; CHECK-LABEL: name: ordered
; CHECK: LD88rp {{.*}}volatile {{.*}}load (s16) from %ir.ptr
define i16 @ordered() {
  %ptr = getelementptr i8, ptr @table, i24 1
  %v = load volatile i16, ptr %ptr, align 1
  ret i16 %v
}
