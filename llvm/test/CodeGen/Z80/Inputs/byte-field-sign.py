"""Check sign extension and shifts of byte fields."""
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
for name, left, right in [('narrow', 4, 4), ('promoted', 3, 3), ('unequal', 3, 4)]:
    for value in range(256):
        cpu = x.CPU(rng)
        cpu.put('e', value)
        cpu.run(program, entry=name)
        signed = ((value << left) + 128) % 256 - 128
        assert cpu.get('a') == (signed >> right) & 255, (name, value)
