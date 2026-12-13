; RUN: %python %S/Inputs/constant-address-arguments.py llc %s %t.dir
; RUN: llc -mattr=+alternate-regs -verify-machineinstrs -print-regusage %s -o %t.s 2>&1 | FileCheck %s --check-prefix=MASK
; RUN: FileCheck %s < %t.s
; RUN: llc -mattr=+alternate-regs -verify-machineinstrs -stop-before=z80-regalloc %s -o - | FileCheck %s --check-prefix=KNOWN
;
; KNOWN-LABEL: name: run
; KNOWN: CALL16 @device
; KNOWN-DAG: BANK_KNOWN16 $hl_alt, 8960
; KNOWN-DAG: BANK_KNOWN16 $de_alt, 8961
; KNOWN: CALL16 @poll
;
; Repeated internal device calls share their port addresses while memory
; barriers keep the cursor synchronized. The polling wrapper preserves the
; same hardware access order and both address arguments on its return.
; The paired exchanges leave the primary pairs and both address pairs intact.
; Only the alternate cursor pair changes.
; MASK-DAG: {{^}}device Clobbered Registers: $a $af $bc_alt $b_alt $c_alt $f $sps $ubc_alt {{$}}
; MASK-DAG: {{^}}poll Clobbered Registers: $a $af $bc_alt $b_alt $c_alt $f $sps $ubc_alt {{$}}
; CHECK-LABEL: run:
; CHECK-DAG: ld hl, 8960
; CHECK-DAG: ld de, 8961
; CHECK: call device
; CHECK-NEXT: call poll
; CHECK-NEXT: call fast_device
; CHECK-NEXT: call device
target triple = "z80"

define internal fastcc void @device() nounwind {
  call void asm sideeffect "di", "~{memory}"()
  store volatile i8 39, ptr inttoptr (i16 8960 to ptr)
  %control = load i8, ptr inttoptr (i16 -16382 to ptr)
  store volatile i8 %control, ptr inttoptr (i16 8961 to ptr)
  store volatile i8 42, ptr inttoptr (i16 8960 to ptr)
  %cursor = load i16, ptr inttoptr (i16 -16384 to ptr), align 1
  %p = inttoptr i16 %cursor to ptr
  %sample = load i8, ptr %p
  store volatile i8 %sample, ptr inttoptr (i16 8961 to ptr)
  %hi = and i16 %cursor, -256
  %inc = add i16 %cursor, 1
  %lo = and i16 %inc, 255
  %next = or i16 %hi, %lo
  store i16 %next, ptr inttoptr (i16 -16384 to ptr), align 1
  call void asm sideeffect "ei", "~{memory}"()
  ret void
}

; Each address occurs once here. Callers already carry both addresses for
; device(), so this helper can share their setup and bank convention.
define internal fastcc void @fast_device() nounwind {
  call void asm sideeffect "di", "~{memory}"()
  store volatile i8 42, ptr inttoptr (i16 8960 to ptr)
  %cursor = load i16, ptr inttoptr (i16 -16384 to ptr), align 1
  %p = inttoptr i16 %cursor to ptr
  %sample = load i8, ptr %p
  store volatile i8 %sample, ptr inttoptr (i16 8961 to ptr)
  %hi = and i16 %cursor, -256
  %inc = add i16 %cursor, 1
  %lo = and i16 %inc, 255
  %next = or i16 %hi, %lo
  store i16 %next, ptr inttoptr (i16 -16384 to ptr), align 1
  call void asm sideeffect "ei", "~{memory}"()
  ret void
}

define internal fastcc void @poll() nounwind {
entry:
  br label %wait
wait:
  %status = load volatile i8, ptr inttoptr (i16 8960 to ptr)
  %bit = and i8 %status, 1
  %ready = icmp ne i8 %bit, 0
  br i1 %ready, label %write, label %wait
write:
  call fastcc void @device()
  ret void
}

define void @run(ptr %output, i8 %count) minsize optsize nounwind {
entry:
  %empty = icmp eq i8 %count, 0
  br i1 %empty, label %exit, label %loop
loop:
  %left = phi i8 [ %count, %entry ], [ %next, %loop ]
  %p = phi ptr [ %output, %entry ], [ %after, %loop ]
  call fastcc void @device()
  call fastcc void @poll()
  call fastcc void @fast_device()
  call fastcc void @device()
  call fastcc void @poll()
  call fastcc void @fast_device()
  call fastcc void @device()
  call fastcc void @poll()
  call fastcc void @fast_device()
  store i8 %left, ptr %p
  %after = getelementptr i8, ptr %p, i16 1
  %next = sub i8 %left, 1
  %done = icmp eq i8 %next, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}
