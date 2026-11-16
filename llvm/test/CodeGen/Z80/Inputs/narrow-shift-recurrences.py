"""Check recurrence outputs and full-width exit values for all byte inputs."""
import importlib.util
from pathlib import Path
import random
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
llc, source, directory = sys.argv[1:]
directory = Path(directory)
directory.mkdir(exist_ok=True)


class CPU(x.CPU):
    def __init__(self, seed):
        super().__init__(random.Random(seed))
        self.trace = []

    def write(self, operand, value, width=1):
        if operand.startswith('(') and self.addr(operand) == 0x6000:
            self.trace.append(value & 255)
        super().write(operand, value, width)


checks = 0
for allocator in ('z80', 'greedy'):
    for banks in ('-alternate-regs', '+alternate-regs'):
        for enabled in (False, True):
            assembly = subprocess.check_output([
                llc, '-regalloc='+allocator, '-mattr='+banks,
                '-z80-narrow-shift-recurrences='+str(enabled).lower(),
                '-verify-machineinstrs', source, '-o', '-'], text=True)
            (directory / f'{allocator}{banks}-{enabled}.s').write_text(assembly)
            program = x.Program(assembly)
            for name in ('logical', 'arithmetic', 'large_shift', 'exact_shift',
                         'unknown', 'growth', 'variable_shift', 'step_observation',
                         'constant_count', 'nine_bits', 'serial'):
                inputs = range(256)
                if name == 'unknown':
                    inputs = (0, 1, 255, 256, 257, 511, 32768, 65535)
                if name == 'nine_bits':
                    inputs = (0, 255, 256, 257, 511)
                if name == 'variable_shift':
                    inputs = (0, 1, 127, 128, 255)
                amounts = (0, 1, 7, 8, 15) if name == 'variable_shift' else (1,)
                for initial in inputs:
                    for count in ((9,) if name in ('constant_count', 'serial') else (0, 1, 2, 7, 9)):
                        if name == 'exact_shift' and initial & ((1 << count)-1):
                            continue
                        for amount in amounts:
                            value = initial
                            expected = []
                            for _ in range(count):
                                expected.append(value & 255)
                                if name == 'growth':
                                    value = (value << 1) & 65535
                                else:
                                    value >>= 8 if name == 'large_shift' else amount
                            cpu = CPU(initial)
                            cpu.put('de', initial)
                            cpu.put('c', count)
                            cpu.put('hl', amount)
                            sp, ix = cpu.sp, cpu.get('ix')
                            cpu.run(program, entry=name)
                            context = (allocator, banks, enabled, name, initial, count, amount)
                            assert cpu.trace == expected, (context, cpu.trace, expected)
                            if name != 'serial':
                                assert cpu.mem[0x6002] + (cpu.mem[0x6003] << 8) == value, context
                            if name == 'step_observation' and count:
                                assert cpu.mem[0x6004] + (cpu.mem[0x6005] << 8) == value, context
                            assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                            checks += 1
print(f'{checks} shift recurrence executions passed')
