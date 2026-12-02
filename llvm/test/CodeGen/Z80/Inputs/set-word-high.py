"""Verify page assignment preserves the low lane, flags and other registers."""
import importlib.util
from pathlib import Path
import random
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
program = x.Program(Path(sys.argv[1]).read_text())
rng = random.Random(671)
checks = 0
for reg in ('hl', 'de', 'bc', 'iy', 'hl_alt', 'de_alt', 'bc_alt'):
    for low in range(256):
        cpu = x.CPU(rng)
        name = reg.removesuffix('_alt')
        if reg.endswith('_alt'):
            cpu.alt[name[1]] = low
        else:
            cpu.put(name, 0xa500 | low)
        expected, alternate = cpu.r.copy(), cpu.alt.copy()
        if reg.endswith('_alt'):
            alternate[name[0]] = 98
        elif name == 'iy':
            expected['iyh'] = 98
        else:
            expected[name[0]] = 98
        sp = cpu.sp
        cpu.run(program, entry='set_' + reg)
        assert cpu.r == expected, (reg, low, cpu.r, expected)
        assert cpu.alt == alternate, (reg, low, cpu.alt, alternate)
        assert cpu.sp == sp + 2
        checks += 1
print(f'{checks} high-lane updates passed')
