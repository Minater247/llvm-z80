"""Check integer-addressed word fields, displacement limits and neighboring bytes."""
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
        for seed in range(32):
            for base in (0, 65535, 65409, 0x30fe):
                for name, offset in [('fields', 2), ('negative', -128),
                                     ('last_word', 126), ('crossing', 127),
                                     ('outside', 128)]:
                    rng = random.Random(seed)
                    cpu = x.CPU(rng)
                    address = (base+offset)&65535
                    value = cpu.mem[address]+256*cpu.mem[(address+1)&65535]
                    delta = rng.randrange(65536)
                    watched = {(base+i)&65535: cpu.mem[(base+i)&65535]
                               for i in range(-129, 131)}
                    result = (value+delta)&65535
                    watched[address] = result&255
                    watched[(address+1)&65535] = result>>8
                    cpu.put('de', base)
                    cpu.put('bc', delta)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry=name)
                    context = (allocator, banks, name, seed, base)
                    assert cpu.get('hl') == result, context
                    assert all(cpu.mem[a] == v for a, v in watched.items()), context
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                    checks += 1
print(f'{checks} integer word-field executions passed')
