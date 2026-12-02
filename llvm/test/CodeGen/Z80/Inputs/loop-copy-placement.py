"""Check recurring copy cursors across dedicated and shared loop exits."""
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
for banks in ('-alternate-regs', '+alternate-regs'):
    assembly = subprocess.check_output([
        llc, '-start-before=z80-regalloc', '-mattr=' + banks,
        '-verify-machineinstrs', source, '-o', '-'], text=True)
    program = x.Program(assembly)
    for entry in ('copy_loop', 'copy_loop_dedicated'):
        for branch in (0, 1):
            for offset in (0, 1, 240, 255):
                cpu = x.CPU(random.Random(offset))
                src, dst = 0x20f0 + offset, 0x60f0 + offset
                count = 3 if branch else 30
                cpu.put('bc', src)
                cpu.put('de', dst)
                cpu.put('a', branch)
                expected = bytearray(cpu.mem)
                expected[dst:dst+count] = expected[src:src+count]
                sp, ix, alternate = cpu.sp, cpu.get('ix'), dict(cpu.alt)
                cpu.run(program, entry=entry)
                context = banks, entry, branch, offset
                assert cpu.mem[:sp-256] == expected[:sp-256], context
                assert cpu.mem[sp+2:] == expected[sp+2:], context
                assert cpu.get('hl') == src + count, context
                assert cpu.get('de') == dst + count, context
                assert cpu.sp == sp + 2 and cpu.get('ix') == ix, context
                if banks == '-alternate-regs':
                    assert cpu.alt == alternate, context
                checks += 1
print(f'{checks} loop-copy executions passed')
