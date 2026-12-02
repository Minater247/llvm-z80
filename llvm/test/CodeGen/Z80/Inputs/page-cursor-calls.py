"""Execute page-local updates across calls that clobber volatile registers."""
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
        text = subprocess.check_output([
            llc, '-regalloc='+allocator, '-mattr='+banks,
            '-verify-machineinstrs', source, '-o', '-'], text=True)
        text += '''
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
'''
        (directory/(allocator+banks+'.s')).write_text(text)
        program = x.Program(text)
        rng = random.Random(791)
        for name, step in (('forward', 1), ('backward', -1)):
            for page in (0, 0x3100, 0x8000, 0xff00):
                for low in range(256):
                    cpu = x.CPU(rng)
                    cursor = page | low
                    cpu.put('de', cursor)
                    expected = bytearray(cpu.mem)
                    for i, value in enumerate((17, 29, 43)):
                        expected[page | ((low+i*step)&255)] = value
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry=name)
                    assert cpu.get('hl') == page | ((low+2*step)&255)
                    assert cpu.mem[:0xef00] == expected[:0xef00]
                    assert cpu.mem[0xf002:] == expected[0xf002:]
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix
                    checks += 1
print(f'{checks} page updates across clobbering calls passed')
