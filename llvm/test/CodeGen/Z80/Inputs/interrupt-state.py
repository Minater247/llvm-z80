"""Check shared register updates, byte wraparound and the memory fallback."""
import importlib.util
from itertools import product
from pathlib import Path
import random
import re
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    "execution", Path(__file__).with_name("z80-execution.py"))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
llc, source, output = sys.argv[1:]
assembly = Path(output).read_text()
ir = Path(source).read_text()
high = ir.replace("and i8 %status, 1", "and i8 %status, -128").replace(
    "icmp ne i8 %bit", "icmp eq i8 %bit")
high_assembly = subprocess.check_output(
    [llc, "-mattr=+alternate-regs,+whole-program-interrupt-abi",
     "-verify-machineinstrs", "-o", "-"], input=high, text=True)


class Transmitter(x.CPU):
    pending = 0

    def read(self, operand, width=1):
        if operand == "(13440)":
            assert self.interrupts_enabled
            self.wait -= 1
            if self.wait == self.trigger:
                self.pending = self.delay
            return self.ready if not self.wait else self.busy
        return super().read(operand, width)

    def interrupt(self):
        assert self.interrupts_enabled
        primary, alternate, sp = self.r.copy(), self.alt.copy(), self.sp
        self.interrupts_enabled = self.saved_interrupts_enabled = False
        self.sp -= 2
        self.run(self.program, entry="handler")
        alternate["c"] = (alternate["c"] + 5) % 256
        assert self.r == primary and self.alt == alternate
        assert self.interrupts_enabled and self.sp == sp

    def instruction_complete(self):
        if self.pending:
            self.pending -= 1
            if not self.pending:
                self.interrupt()


# Deliver an interrupt after the status read, the rotate or the branch.
# Exercise both outcomes of the branch and both polarities of the ready bit.
schedules = [(None, 0), *product(range(4), range(1, 4))]
for asm, busy, ready in ((assembly, 0, 1), (high_assembly, 128, 0)):
    program = x.Program(asm.replace("(head)", "(16384)"))
    loop = next(name for name, pc in program.labels.items()
                if program.code[pc] == ("call", ["device"]))
    for seed, (trigger, delay) in product(range(32), schedules):
        cpu = Transmitter(random.Random(seed))
        cpu.program = program
        cpu.busy, cpu.ready = busy, ready
        cpu.trigger, cpu.delay = trigger, delay
        slot = 255 - seed
        cpu.write("(16384)", 0x5500 + slot, 2)
        cpu.run(program, entry="main", aborts=[loop])
        assert cpu.interrupts_enabled
        poll_count = 1 if trigger is None else 6
        for entry, count in (("device", 1), ("handler", 5), ("poll", poll_count),
                             ("handler", 5), ("device", 1)):
            cpu.reads.clear()
            if entry == "handler":
                cpu.interrupt()
            else:
                cpu.wait = 4
                cpu.sp -= 2
                cpu.run(program, entry=entry, max_steps=256)
            samples = [a for a in cpu.reads if 0x5500 <= a < 0x5600]
            assert samples == [0x5500 + (slot + i) % 256 for i in range(count)]
            slot = (slot + count) % 256
            assert cpu.mem[13441] == cpu.mem[samples[-1]]
            assert cpu.alt["b"] == 0x55 and cpu.alt["c"] == slot
            assert cpu.interrupts_enabled and cpu.sp == 0xf000
            if entry == "poll":
                assert cpu.wait == 0 and not cpu.pending

# Keep the memory copy if a device routine calls another function.
nested = ir.replace('  call void asm sideeffect "", "~{memory}"()',
                    '  call fastcc void @notify()')
nested += """
define internal fastcc void @notify() minsize optsize nounwind noinline {
  call void asm sideeffect "", "~{memory}"()
  ret void
}
"""
nested_asm = subprocess.check_output(
    [llc, "-mattr=+alternate-regs,+whole-program-interrupt-abi",
     "-verify-machineinstrs", "-o", "-"], input=nested, text=True)
handler = nested_asm.split("\nhandler:", 1)[1].split(".Lfunc_end", 1)[0]
assert re.search(r"ld\s+\(head\), bc.*call\s+switch.*ld\s+bc, \(head\)",
                 handler, re.S), handler

for case, text in {
    "default": ir,
    "escaped": ir + "\n@alias_ptr = global ptr @head\n",
    "opaque": ir.replace("loop:\n", 'loop:\n  call void asm sideeffect "nop", ""()\n'),
    "unmasked": ir.replace("loop:\n", "loop:\n  store i16 42, ptr @head\n"),
    "nested": ir.replace('  call fastcc void @event()',
                         '  call void asm sideeffect "ei", "~{memory}"()\n  call fastcc void @event()', 1),
    "other_entry": ir + "\ndefine void @extra() { ret void }\n",
}.items():
    features = "+alternate-regs"
    if case != "default":
        features += ",+whole-program-interrupt-abi"
    result = subprocess.check_output(
        [llc, "-mattr=" + features, "-verify-machineinstrs", "-o", "-"],
        input=text, text=True)
    handler = result.split("\nhandler:", 1)[1].split(".Lfunc_end", 1)[0]
    device = result.split("\ndevice:", 1)[1].split(".Lfunc_end", 1)[0]
    assert re.search(r"ld\s+\(head\),", device), (case, device)
    assert re.search(r"push\s+bc", handler), (case, handler)
