"""Execute conditional word additions across both outcomes and word wraparound."""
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
        program = x.Program(assembly.replace('(condition_value)', '(16384)'))
        for cursor in (0, 1, 255, 256, 32767, 32768, 65534, 65535):
            for value in (0, 1, 127, 255, 256, 32767, 32768, 65535):
                for name, condition in [('advance_eq', value == 0),
                                        ('advance_ult', value < 256),
                                        ('advance_commuted', value == 0),
                                        ('shared_condition', value == 0)]:
                    cpu = x.CPU(random.Random(checks))
                    cpu.put('de', cursor)
                    cpu.put('bc', value)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry=name)
                    context = (allocator, banks, name, cursor, value)
                    assert cpu.get('hl') == (cursor+condition)&65535, context
                    if name == 'shared_condition':
                        assert cpu.mem[16384]+256*cpu.mem[16385] == condition, context
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                    checks += 1
print(f'{checks} conditional word-step executions passed')
