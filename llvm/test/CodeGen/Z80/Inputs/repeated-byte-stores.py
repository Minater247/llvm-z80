"""Check repeated byte stores, overlapping ranges and accumulator clobbers."""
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
    def __init__(self, seed, addresses):
        super().__init__(random.Random(seed))
        self.addresses = addresses
        self.trace = []

    def read(self, operand, width=1):
        value = super().read(operand, width)
        if operand.startswith('(') and self.addr(operand) in self.addresses:
            self.trace.append(('read', self.addr(operand), value))
        return value

    def write(self, operand, value, width=1):
        if operand.startswith('(') and self.addr(operand) in self.addresses:
            self.trace.append(('write', self.addr(operand), value & 255))
        super().write(operand, value, width)


checks = 0
for allocator in ('z80', 'greedy'):
    for banks in ('-alternate-regs', '+alternate-regs'):
        for clobber in (False, True):
            text = Path(source).read_text()
            if clobber:
                text = text.replace('  %second =',
                    '  store volatile i8 %remaining, ptr inttoptr (i16 16384 to ptr)\n  %second =')
            ir = directory / f'{allocator}{banks}-{clobber}.ll'
            ir.write_text(text)
            selected = subprocess.check_output(
                [llc, '-stop-after=instruction-select', str(ir), '-o', '-'],
                text=True)
            assert ('LD8gp' in selected) == clobber
            assert ('LD8ap' in selected) != clobber
            assembly = subprocess.check_output(
                [llc, '-regalloc='+allocator, '-mattr='+banks,
                 '-verify-machineinstrs', str(ir), '-o', '-'], text=True)
            program = x.Program(assembly)
            for seed in range(4):
                for source_address in (0, 255, 0x30fe, 0xfffe):
                    for distance in (-3, 0, 1, 3, 0x2000):
                        for count in (0, 1, 2, 7):
                            dest = (source_address + distance) & 65535
                            addresses = {16384} if clobber else set()
                            addresses.update((source_address+i) & 65535 for i in range(count))
                            addresses.update((dest+i) & 65535 for i in range(count*2))
                            cpu = CPU(seed, addresses)
                            memory = bytearray(cpu.mem)
                            expected = []
                            for i in range(count):
                                src, dst = (source_address+i)&65535, (dest+2*i)&65535
                                value = memory[src]
                                expected.append(('read', src, value))
                                memory[dst] = value
                                expected.append(('write', dst, value))
                                if clobber:
                                    memory[16384] = count-i
                                    expected.append(('write', 16384, count-i))
                                second = (dst+1)&65535
                                memory[second] = value
                                expected.append(('write', second, value))
                            cpu.put('de', source_address)
                            cpu.put('bc', dest)
                            cpu.put('l', count)
                            sp, ix = cpu.sp, cpu.get('ix')
                            cpu.run(program, entry='repeat')
                            context = (allocator, banks, clobber, seed, source_address, distance, count)
                            assert cpu.trace == expected, (context, cpu.trace, expected)
                            assert all(cpu.mem[a] == memory[a] for a in addresses), context
                            assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                            checks += 1
print(f'{checks} repeated-byte executions passed')
