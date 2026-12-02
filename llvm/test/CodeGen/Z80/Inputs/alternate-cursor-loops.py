"""Execute mixed-bank loop repairs and compare the unrepaired loop's cost."""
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
programs = {}
for repair in (False, True):
    text = subprocess.check_output([
        llc, '-mattr=+alternate-regs', '-start-before=z80-regalloc',
        '-z80-index-loop-regions='+str(repair).lower(),
        '-verify-machineinstrs', source, '-o', '-'], text=True)
    text += """
clobber:
ld bc, 1234
ld de, 5678
ld hl, 9012
ld iy, 3456
xor a
ret
loop_clobber:
ld iy, 2345
xor a
ret
"""
    (directory/(str(repair)+'.s')).write_text(text)
    programs[repair] = x.Program(text)
checks = 0
for high in (0, 0x3100, 0xff00):
    for low in range(256):
        cycles = {}
        for repair, program in programs.items():
            cpu = x.CPU(random.Random(197+low))
            start = high | low
            cpu.put('de', start)
            expected = bytearray(cpu.mem)
            value = expected[16384]
            for i in range(128):
                address = (start+i)&65535
                expected[address] = (expected[address]+value)&255
            sp, ix = cpu.sp, cpu.get('ix')
            cpu.run(program, entry='mixed_loop')
            assert cpu.get('hl') == (start+128)&65535
            assert cpu.mem[:0xef00] == expected[:0xef00]
            assert cpu.mem[0xf002:] == expected[0xf002:]
            assert cpu.sp == sp+2 and cpu.get('ix') == ix
            cycles[repair] = cpu.cycles
            checks += 1
        assert cycles[True] < cycles[False], cycles
print(f'{checks} mixed-bank loop executions passed; repaired loops are faster')
