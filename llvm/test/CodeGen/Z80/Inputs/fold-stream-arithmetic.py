"""Check folded stream arithmetic, cursor updates, barriers and carry flags."""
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
checks = 0
for allocator in ('z80', 'greedy'):
    for banks in ('-alternate-regs', '+alternate-regs'):
        assembly = subprocess.check_output([
            llc, '-O2', '-start-before='+('z80-regalloc' if allocator == 'z80' else 'greedy'),
            '-regalloc='+allocator,
            '-mattr='+banks, '-verify-machineinstrs', source, '-o', '-'], text=True)
        (directory / f'{allocator}{banks}.s').write_text(assembly)
        program = x.Program(assembly)
        for name in ('add_next', 'sat_next', 'sub_previous', 'observed_next',
                     'second_update', 'changed_lane', 'ordered',
                     'intervening_store', 'live_flags'):
            for base in (0, 0xff, 0x30ff, 0xffff):
                for distance in (0, 1, 0x200):
                    dest = (base+distance) & 65535
                    for sample in (0, 1, 63, 127, 128, 129, 254, 255):
                        for other in (0, 1, 127, 128, 255):
                            cpu = x.CPU(random.Random(sample*256+other))
                            cpu.mem[dest], cpu.mem[base] = other, sample
                            lhs = cpu.mem[dest]
                            if name == 'intervening_store':
                                lhs = 99
                            if name == 'sat_next':
                                signed = lambda n: n if n < 128 else n-256
                                result = max(-128, min(127, signed(lhs)+signed(sample))) & 255
                            elif name == 'sub_previous':
                                result = (lhs-sample) & 255
                            else:
                                result = (lhs+sample+int(name == 'live_flags' and lhs+sample > 255)) & 255
                            step = -1 if name == 'sub_previous' else 2 if name == 'second_update' else 1
                            cursor = (base+step) & 65535
                            if name == 'changed_lane':
                                cursor = (cursor & 0xff00) | 77
                            cpu.put('de', base)
                            cpu.put('bc', dest)
                            sp, ix = cpu.sp, cpu.get('ix')
                            cpu.run(program, entry=name)
                            context = (allocator, banks, name, base, distance, sample, other)
                            assert cpu.mem[dest] == result, (context, cpu.mem[dest], result)
                            assert cpu.get('hl') == cursor, context
                            assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                            checks += 1
print(f'{checks} stream arithmetic executions passed')
