"""Check wrapped cursor tails and memory order through either loop or bypass."""
import importlib.util
from pathlib import Path
import random
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)


class CPU(x.CPU):
    def __init__(self, seed):
        super().__init__(random.Random(seed))
        self.trace = []

    def read(self, operand, width=1):
        value = super().read(operand, width)
        if operand.startswith('(') and 0x6000 <= self.addr(operand) < 0x6100:
            self.trace.append(('read', self.addr(operand), value))
        return value

    def write(self, operand, value, width=1):
        if operand.startswith('(') and self.addr(operand) == 0x4000:
            self.trace.append(('write', 0x4000, value & 255))
        super().write(operand, value, width)


llc, source = sys.argv[1:]
checks = 0
for allocator in ('z80', 'greedy'):
    for banks in ('-alternate-regs', '+alternate-regs'):
        for enabled in ('true', 'false'):
            assembly = subprocess.check_output([
                llc, '-O2', '-regalloc=' + allocator, '-mattr=' + banks,
                '-verify-machineinstrs', '-z80-reuse-loop-exit-offsets=' + enabled,
                '-z80-reuse-byte-offsets=' + enabled, source, '-o', '-'], text=True)
            program = x.Program(assembly)
            for seed in range(4):
                for start in (0, 1, 250, 254, 255, 65535):
                    for groups in (0, 1, 2, 7):
                        for choice in (0, 1):
                            cpu = CPU(seed)
                            cpu.put('de', start)
                            cpu.put('c', groups)
                            cpu.put('b', choice)
                            stride = 6 if choice else 5
                            expected = []
                            for group in range(groups):
                                for offset in range(3):
                                    address = 0x6000 | ((start + stride * group + offset) & 255)
                                    value = cpu.mem[address]
                                    expected += [('read', address, value), ('write', 0x4000, value)]
                            result = 0x6000 | ((start + stride * max(0, groups - 1) + 3) & 255)
                            sp, ix, alternate = cpu.sp, cpu.get('ix'), dict(cpu.alt)
                            cpu.run(program, entry='exit_offset')
                            context = allocator, banks, enabled, seed, start, groups, choice
                            assert cpu.trace == expected, context
                            assert cpu.get('hl') == result, context
                            assert cpu.sp == sp + 2 and cpu.get('ix') == ix, context
                            if banks == '-alternate-regs':
                                assert cpu.alt == alternate, context
                            checks += 1
print(f'{checks} loop-exit executions passed')
