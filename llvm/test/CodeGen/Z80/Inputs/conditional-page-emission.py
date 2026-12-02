"""Check page-step emission for main pairs, index halves and condition codes."""
import importlib.util
from pathlib import Path
import random
import sys
spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
program = x.Program(Path(sys.argv[1]).read_text())
checks = 0
rng = random.Random(683)
for flags in range(256):
    for value in (0, 1, 255, 256, 32767, 32768, 65534, 65535):
        for pair, bit, step in [('bc', 64, 256), ('de', 1, -256),
                                 ('ix', 4, 256), ('iy', 128, -256)]:
            cpu = x.CPU(rng)
            cpu.put(pair, value)
            cpu.put('f', flags)
            expected = cpu.r.copy()
            cpu.put(pair, (value + (step if flags & bit else 0)) & 65535)
            result = cpu.r.copy()
            cpu.r = expected
            alternate, sp = cpu.alt.copy(), cpu.sp
            cpu.run(program, entry='page_'+pair)
            result['f'] = cpu.get('f')
            assert cpu.r == result, (flags, value, pair)
            assert cpu.alt == alternate and cpu.sp == sp+2
            checks += 1
print(f'{checks} conditional page emissions passed')
