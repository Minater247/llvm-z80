"""Check loop placement repairs with aliasing, byte wrap and word wrap."""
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
for banks in ('-alternate-regs', '+alternate-regs'):
    programs = {}
    for repair in (False, True):
        assembly = subprocess.check_output([
            llc, '-start-before=z80-regalloc', '-verify-machineinstrs',
            '-mattr='+banks, '-z80-index-loop-regions='+str(repair).lower(),
            source, '-o', '-'], text=True)
        (directory / f'{banks}-{repair}.s').write_text(assembly)
        programs[repair] = x.Program(assembly)
    for name in ('mix_loop', 'fixed_address'):
        for seed in range(12):
            for base in (0, 1, 3, 15, 0x4000, 0x4001, 0x40ff, 0xffff):
                cycles = {}
                for repair, program in programs.items():
                    cpu = x.CPU(random.Random(seed))
                    expected = cpu.mem.copy()
                    count = 4 * ((base & 255) or 256)
                    for offset in range(count):
                        dest = 0x4000 | (offset & 255)
                        expected[dest] = (expected[dest] + expected[(base+offset) & 65535]) & 255
                    cpu.put('de', base)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry=name)
                    context = (banks, name, seed, base, repair)
                    assert cpu.mem[0x4000:0x4100] == expected[0x4000:0x4100], context
                    assert cpu.get('hl') == (base+count) & 65535, context
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                    cycles[repair] = cpu.cycles
                    checks += 1
                if name == 'mix_loop':
                    assert cycles[True] < cycles[False], (context, cycles)
print(f'{checks} loop placement executions passed')
