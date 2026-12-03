"""Execute adjacent word copies through integer and pointer addresses."""
import importlib.util
from pathlib import Path
import random
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
llc, source = sys.argv[1:]
checks = 0
for allocator in ('z80', 'greedy'):
    for banks in ('-alternate-regs', '+alternate-regs'):
        assembly = subprocess.check_output([
            llc, '-regalloc='+allocator, '-mattr='+banks,
            '-verify-machineinstrs', source, '-o', '-'], text=True)
        program = x.Program(assembly)
        rng = random.Random(19)
        for prefix in ('integer_', 'pointer_'):
            for step in (2, -2):
                name = prefix+('forward' if step == 2 else 'backward')
                for page in (0, 0x2700, 0xfb00, 0xfd00, 0xff00):
                    for low in (0, 1, 2, 125, 126, 127, 128, 252, 253, 254, 255):
                        base = page+low
                        cpu = x.CPU(rng)
                        expected = {}
                        for i in (0, 1):
                            for byte in (0, 1):
                                expected[(base+1026+i*step+byte)&65535] = (
                                    cpu.mem[(base+514+i*step+byte)&65535])
                        cpu.put('de', base)
                        sp, ix = cpu.sp, cpu.get('ix')
                        cpu.run(program, entry=name)
                        context = (allocator, banks, name, base)
                        assert all(cpu.mem[a] == v for a, v in expected.items()), context
                        assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                        checks += 1
print(f'{checks} adjacent word-copy executions passed')
