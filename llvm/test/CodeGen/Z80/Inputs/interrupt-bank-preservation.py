"""Check both register banks around explicit alternate-bank interrupt work."""
import importlib.util
from pathlib import Path
import random
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
program = x.Program(Path(sys.argv[1]).read_text())
for name in ('bank_irq', 'read_irq', 'advance_irq'):
    for seed in range(256):
        cpu = x.CPU(random.Random(seed))
        # Keep the read outside the interrupt stack and observed output.
        cpu.write('de', 0x6000 | (seed * 251 & 8191))
        old, alt, sp, value = cpu.r.copy(), cpu.alt.copy(), cpu.sp, cpu.get('de')
        sample = cpu.mem[value]
        cpu.run(program, entry=name)
        if name == 'bank_irq':
            assert cpu.read('(20736)', 2) == value, seed
        elif name == 'read_irq':
            assert cpu.mem[20738] == sample, seed
            assert cpu.mem[20739] == old['a'], seed
        else:
            assert cpu.read('(20740)', 2) == (value + 1) & 65535, seed
        assert cpu.r == old, (name, seed, old, cpu.r)
        assert cpu.alt == alt, (name, seed, alt, cpu.alt)
        assert cpu.sp == sp+2 and cpu.interrupts_enabled, (name, seed)
print('768 banked interrupt executions passed')
