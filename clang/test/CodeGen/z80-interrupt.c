// RUN: %clang_cc1 -triple z80 -emit-llvm -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple ez80 -emit-llvm -o - %s | FileCheck %s

// CHECK: @llvm.compiler.used = {{.*}}@irq{{.*}}@named_irq{{.*}}@nmi
// CHECK: define{{.*}} void @irq() #[[IRQ:[0-9]+]]
__attribute__((interrupt)) void irq(void) {}
// CHECK: define{{.*}} void @named_irq() #[[IRQ]]
__attribute__((interrupt("IRQ"))) void named_irq(void) {}
// CHECK: define{{.*}} void @nmi() #[[NMI:[0-9]+]]
__attribute__((interrupt("NMI"))) void nmi(void) {}
// CHECK: attributes #[[IRQ]] = { {{.*}}noinline{{.*}}"interrupt"="Generic"
// CHECK: attributes #[[NMI]] = { {{.*}}noinline{{.*}}"interrupt"="NMI"
