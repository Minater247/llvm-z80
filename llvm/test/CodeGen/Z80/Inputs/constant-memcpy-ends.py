"""Check pointer and integer copy ends, wrapping and call clobbers."""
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
        for entry in ('integer_ends', 'pointer_ends', 'short_ends', 'ends_call',
                      'offset_ends', 'different_end'):
            for offset in (-1, 0, 1, 250, 255):
                count = 4 if entry == 'short_ends' else 10
                cpu = x.CPU(random.Random(offset))
                src, dst = (65536-count if offset == -1 else 0x20f0+offset), 0x60f0+offset
                cpu.put('de', src)
                cpu.put('bc', dst)
                if entry in ('offset_ends', 'different_end'):
                    src = (src + 1) & 65535
                if entry == 'offset_ends':
                    dst -= 2
                expected = bytes(cpu.mem[(src+i) & 65535] for i in range(count))
                sp, ix = cpu.sp, cpu.get('ix')
                cpu.run(program, entry=entry)
                context = allocator, banks, entry, offset
                assert bytes(cpu.mem[dst:dst+count]) == expected, context
                result = src+count-1 if entry == 'different_end' else (src+count) ^ (dst+count)
                assert cpu.get('hl') == result & 65535, context
                assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                checks += 1
print(f'{checks} constant-copy end executions passed')
