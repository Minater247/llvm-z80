"""Exercise both select edges and a shared update for every input byte."""
import importlib.util
from pathlib import Path
import random
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
program = x.Program(Path(sys.argv[1]).read_text())
rng = random.Random(503)
for value in range(256):
    base = value & 7
    changed = base | 240
    result = changed if value & 8 else base
    for name, expected in [('set', result),
                           ('invert', base if value & 8 else base ^ 5),
                           ('shared', (result + changed) & 255)]:
        cpu = x.CPU(rng)
        cpu.put('e', value)
        cpu.run(program, entry=name)
        assert cpu.get('a') == expected, (name, value)
