"""Check guarded countdowns, underflow, and full-width observations."""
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
for banks in ('-alternate-regs', '+alternate-regs'):
    for enabled in (False, True):
        assembly = subprocess.check_output([
            llc, '-mattr='+banks,
            '-z80-narrow-counter-recurrences='+str(enabled).lower(),
            '-verify-machineinstrs', source, '-o', '-'], text=True)
        (directory / f'{banks}-{enabled}.s').write_text(assembly)
        program = x.Program(assembly)
        for name, step, guard in (('byte', 7, 7), ('unit', 1, 1),
                                  ('maximum', 255, 255), ('underflow', 7, 6),
                                  ('unknown', 7, 7), ('wide_step', 256, 256),
                                  ('countup', 1, 0), ('overflow', 2, 0)):
            inputs = range(256) if name != 'unknown' else (0, 1, 255, 256, 511, 65535)
            for initial in inputs:
                for count in ((0, 1, 127, 254, 255) if guard == 0 else (0, 1, 3, 9)):
                    cpu = x.CPU(random.Random(initial))
                    cpu.put('de', initial)
                    cpu.put('c', count)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry=name)
                    expected = initial
                    iterations = 0
                    while (expected < count if guard == 0 else
                           expected >= guard and iterations < count):
                        expected = (expected + step if guard == 0 else expected - step) & 65535
                        iterations += 1
                    context = (banks, enabled, name, initial, count)
                    assert cpu.mem[0x6002] + (cpu.mem[0x6003] << 8) == expected, context
                    if iterations:
                        assert cpu.mem[0x6000] + (cpu.mem[0x6001] << 8) == expected, context
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                    checks += 1
        for initial in range(256):
            for limit in (0, 1, 3, 6, 7, 255):
                cpu = x.CPU(random.Random(initial))
                cpu.put('de', initial)
                cpu.put('c', limit)
                cpu.run(program, entry='exit_comparison')
                assert cpu.mem[0x6002] == (initial % 7 < limit), (banks, enabled, initial, limit)
                assert cpu.mem[0x6003] == 0
                checks += 1
print(f'{checks} countdown executions passed')
