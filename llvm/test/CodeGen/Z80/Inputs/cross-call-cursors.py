"""Check adjacent cursor reuse across calls, including retained bases and wrap."""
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
for step in (1, -1):
    text = Path(source).read_text().replace('i16 %base, 2', f'i16 %base, {2*step}')
    text = text.replace('i16 %base, 3', f'i16 %base, {3*step}')
    path = directory/('input'+str(step)+'.ll')
    path.write_text(text)
    for allocator in ('z80', 'greedy'):
        for banks in ('-alternate-regs', '+alternate-regs'):
            assembly = subprocess.check_output([
                llc, '-regalloc='+allocator, '-mattr='+banks,
                '-verify-machineinstrs', str(path), '-o', '-'], text=True)
            assembly += """
indexed:
clobber:
ld bc, 1234
ld de, 5678
ld hl, 9012
ld iy, 3456
exx
ld bc, 9876
ld de, 5432
ld hl, 1098
exx
xor a
ret
"""
            program = x.Program(assembly)
            rng = random.Random(137)
            for name in ('crossing', 'retained', 'indexed_crossing'):
                for page in (0, 0x3100, 0xff00):
                    for low in range(256):
                        cpu = x.CPU(rng)
                        base = page | low
                        cpu.put('de', base)
                        sp, ix = cpu.sp, cpu.get('ix')
                        cpu.run(program, entry=name)
                        assert cpu.get('hl') == (base+3*step)&65535
                        assert cpu.mem[(base+2*step)&65535] == 17
                        if name == 'retained':
                            assert int.from_bytes(cpu.mem[24576:24578], 'little') == base
                        assert cpu.sp == sp+2 and cpu.get('ix') == ix
                        checks += 1
print(f'{checks} adjacent cursors across clobbering calls passed')
