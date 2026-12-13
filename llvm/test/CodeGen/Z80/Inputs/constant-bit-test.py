"""Check mask membership and its complement for every input byte."""
import importlib.util
from pathlib import Path
import random
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
program = x.Program(Path(sys.argv[1]).read_text())
rng = random.Random(149)
for name, mask, width in [('holes', 0x8888, 16), ('sparse', 10, 8),
                          ('irregular', 23, 8)]:
    for value in range(256):
        cpu = x.CPU(rng)
        cpu.put('e', value)
        cpu.run(program, entry=name)
        expected = 9 if mask & (1 << (value % width)) else 42
        assert cpu.get('a') == expected, (name, value, cpu.get('a'), expected)
