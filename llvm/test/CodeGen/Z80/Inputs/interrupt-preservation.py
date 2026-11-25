"""Check interrupt register preservation, stack frames and return enables."""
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
for banks in (False, True):
    for allocator in ('z80', 'greedy'):
        assembly = subprocess.check_output([
            llc, '-O2', '-regalloc='+allocator,
            '-mattr='+('+' if banks else '-')+'alternate-regs',
            '-verify-machineinstrs', source, '-o', '-'], text=True)
        (directory / f'{allocator}-{banks}.s').write_text(assembly)
        work = '''
work:
 ld a, (de)
 inc a
 ld (de), a
'''
        if banks:
            work += '''
 exx
 ld bc, 1234
 ld de, 5678
 ld hl, 9012
 exx
 ex af, af'
 xor a
 ex af, af'
'''
        work += '''
 ld bc, 4321
 ld de, 8765
 ld hl, 2109
 ld iy, 1111
 xor a
 ret
'''
        program = x.Program(assembly + work)
        for name in ('leaf_irq', 'call_irq', 'nmi_handler', 'frame_irq'):
            for seed in range(64):
                cpu = x.CPU(random.Random(seed))
                old, alt, sp = cpu.r.copy(), cpu.alt.copy(), cpu.sp
                expected = list(cpu.mem[20480:20485])
                cpu.saved_interrupts_enabled = bool(seed & 1) if name == 'nmi_handler' else False
                if name == 'leaf_irq':
                    value = ((expected[0] | expected[1] << 8) + 1) & 65535
                    expected[:2] = [value & 255, value >> 8]
                elif name == 'call_irq':
                    expected[2] = (expected[2] + 1) & 255
                elif name == 'nmi_handler':
                    expected[3] = (expected[3] + 1) & 255
                else:
                    expected[4] = 18
                cpu.run(program, entry=name)
                context = (banks, allocator, name, seed)
                assert list(cpu.mem[20480:20485]) == expected, context
                assert cpu.r == old, (context, old, cpu.r)
                assert cpu.alt == alt, (context, alt, cpu.alt)
                assert cpu.sp == sp + 2, context
                assert cpu.interrupts_enabled == (bool(seed & 1) if name == 'nmi_handler' else True), context
                checks += 1
print(f'{checks} interrupt executions passed')
