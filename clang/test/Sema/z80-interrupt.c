// RUN: %clang_cc1 -triple z80 -fsyntax-only -verify %s
// RUN: %clang_cc1 -triple ez80 -fsyntax-only -verify %s
// RUN: %clang_cc1 -triple z80 -x c++ -fsyntax-only -verify %s

__attribute__((interrupt)) void irq(void);
__attribute__((interrupt("IRQ"))) void named(void);
__attribute__((interrupt("NMI"))) void nmi(void);
__attribute__((interrupt)) int bad_result(void); // expected-error {{Z80 interrupt handlers must have type 'void (void)'}}
__attribute__((interrupt)) void bad_parameter(int); // expected-error {{Z80 interrupt handlers must have type 'void (void)'}}
__attribute__((interrupt("IRQ", "NMI"))) void too_many(void); // expected-error {{'interrupt' attribute takes no more than 1 argument}}
__attribute__((interrupt(1))) void not_string(void); // expected-error {{expected string literal as argument of 'interrupt' attribute}}
__attribute__((interrupt("Nested"))) void unknown(void); // expected-warning {{'interrupt' attribute argument not supported: Nested}}
__attribute__((interrupt, interrupt("NMI"))) void conflict(void); // expected-error {{'interrupt' and 'interrupt' attributes are not compatible}}
void call(void) {
  irq(); // expected-error {{interrupt service routine cannot be called directly}}
}
void (*vector)(void) = irq;

#ifdef __cplusplus
__attribute__((interrupt)) void variadic(...); // expected-error {{Z80 interrupt handlers must have type 'void (void)'}}
struct Device {
  __attribute__((interrupt)) void instance(); // expected-error {{Z80 interrupt handlers must have type 'void (void)'}}
  __attribute__((interrupt)) static void handler();
};
#endif
