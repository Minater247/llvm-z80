"""Check commutative memory operands, saturation, aliases and access order."""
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
            llc, '-O2', '-regalloc=' + allocator, '-mattr=' + banks,
            '-verify-machineinstrs', source, '-o', '-'], text=True)
        program = x.Program(assembly)
        rng = random.Random(185)
        for op in ('add', 'and', 'or', 'xor', 'sat'):
            for reverse in (False, True):
                entry = op + ('_reverse' if reverse else '')
                for value in range(256):
                    for alias in (False, True):
                        cpu = x.CPU(rng)
                        src, dst = 0x3000, 0x3000 if alias else 0x3100
                        other = value if alias else (value * 73 + 19) & 255
                        cpu.mem[src], cpu.mem[dst] = value, other
                        cpu.put('de', src)
                        cpu.put('bc', dst)
                        sp, ix, alternate = cpu.sp, cpu.get('ix'), dict(cpu.alt)
                        cpu.run(program, entry=entry)
                        if op == 'sat':
                            signed = lambda v: v - 256 if v & 128 else v
                            result = max(-128, min(127, signed(value) + signed(other))) & 255
                        else:
                            result = {'add': value + other, 'and': value & other,
                                      'or': value | other, 'xor': value ^ other}[op] & 255
                        context = allocator, banks, entry, value, alias
                        assert cpu.mem[dst] == result, context
                        assert cpu.writes <= {dst} | set(range(sp - 256, sp)), context
                        assert cpu.sp == sp + 2 and cpu.get('ix') == ix, context
                        if banks == '-alternate-regs':
                            assert cpu.alt == alternate, context
                        checks += 1
print(f'{checks} read/modify/write executions passed')
