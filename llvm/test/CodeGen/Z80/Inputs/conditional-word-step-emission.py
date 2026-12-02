"""Check conditional pair updates, index prefixes, flags and wraparound."""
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
for flags in range(256):
    for value in (0, 1, 255, 256, 32767, 32768, 65534, 65535):
        cpu = x.CPU(random.Random(checks))
        cpu.put('f', flags)
        for pair in ('bc', 'de', 'ix', 'iy'):
            cpu.put(pair, value)
        cpu.run(program, entry='steps')
        for pair, step in (('bc', 1), ('de', -1), ('ix', 1), ('iy', -1)):
            assert cpu.get(pair) == (value + step) & 65535, (flags, value, pair)
        assert cpu.get('f') == flags, (flags, value)
        checks += 1
print(f'{checks} conditional pair emission executions passed')
