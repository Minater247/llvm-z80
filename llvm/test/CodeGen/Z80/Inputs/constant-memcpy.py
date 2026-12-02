"""Check fixed copies, inline copies, fills and untouched memory."""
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
            llc, '-regalloc=' + allocator, '-mattr=' + banks,
            '-verify-machineinstrs', source, '-o', '-'], text=True)
        assert '_memcpy' not in assembly
        assembly += '\nopaque:\nld bc, 12345\nld de, 23456\nld hl, 34567\nld a, 91\nret\n'
        program = x.Program(assembly)
        for count in (0, 1, 2, 6, 7, 10, 16, 32, 255, 256, 1023):
            for suffix in ('', '_inline'):
                for offset in (0, 1, 254, 255):
                    cpu = x.CPU(random.Random(count + offset))
                    dst, src = 0x6000 + offset, 0x2000 + offset
                    cpu.put('de', dst)
                    cpu.put('bc', src)
                    before = bytes(cpu.mem)
                    expected = bytearray(before)
                    expected[dst:dst+count] = before[src:src+count]
                    sp, ix, alternate = cpu.sp, cpu.get('ix'), dict(cpu.alt)
                    entry = f'copy{count}' + suffix
                    cpu.run(program, entry=entry)
                    context = allocator, banks, entry, offset
                    assert cpu.mem[:sp-256] == expected[:sp-256], context
                    assert cpu.mem[sp+2:] == expected[sp+2:], context
                    assert cpu.writes <= set(range(dst, dst+count)) | set(range(sp-256, sp)), context
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                    if banks == '-alternate-regs':
                        assert cpu.alt == alternate, context
                    checks += 1
        for count in (0, 1, 2, 4, 5, 7, 10, 256):
            for offset in (0, 255):
                cpu = x.CPU(random.Random(count + offset))
                dst = 0x60f0 + offset
                cpu.put('de', dst)
                expected = bytearray(cpu.mem)
                expected[dst:dst+count] = bytes([37]) * count
                sp, ix = cpu.sp, cpu.get('ix')
                cpu.run(program, entry=f'fill{count}')
                context = allocator, banks, 'fill', count, offset
                assert cpu.mem[:sp-256] == expected[:sp-256], context
                assert cpu.mem[sp+2:] == expected[sp+2:], context
                assert cpu.sp == sp + 2 and cpu.get('ix') == ix, context
                checks += 1
print(f'{checks} constant-copy executions passed')
