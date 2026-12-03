"""Check masked private-word updates against complete-word store semantics."""
import importlib.util
from pathlib import Path
import random
import re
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
        for variant in ('low', 'high', 'commuted', 'escaped', 'volatile',
                        'barrier', 'overwritten', 'two_updates', 'bits'):
            ir = Path(source).read_text()
            high = variant == 'high'
            if high:
                ir = ir.replace('%old, -256', '%old, 255').replace('%input, 255', '%input, -256')
            if variant == 'commuted':
                ir = ir.replace('%keep, %changed', '%changed, %keep')
            if variant == 'escaped':
                ir += '\n@escape = global ptr @word\n'
            if variant == 'volatile':
                ir = ir.replace('load i16, ptr @word', 'load volatile i16, ptr @word')
            if variant == 'barrier':
                ir = ir.replace('  %keep =', '  call void asm sideeffect "ld hl, 21845\\0Ald (8192), hl", "~{hl},~{memory}"()\n  %keep =')
            if variant == 'overwritten':
                ir = ir.replace('  %keep =', '  store i16 21845, ptr @word, align 1\n  %keep =')
            if variant == 'two_updates':
                ir = ir.replace('  %keep =', '''  %oldlow = and i16 %old, 255
  %newhigh = and i16 %input, -256
  %first = or i16 %oldlow, %newhigh
  store i16 %first, ptr @word, align 1
  %keep =''')
            if variant == 'bits':
                ir = ir.replace('%old, -256', '%old, -128').replace('%input, 255', '%input, 127')
            path = directory / f'{allocator}-{banks}-{variant}.ll'
            path.write_text(ir)
            args = [llc, '-O2', '-regalloc='+allocator,
                    '-mattr='+('+' if banks else '-')+'alternate-regs',
                    '-verify-machineinstrs', str(path)]
            prepared = subprocess.check_output([*args, '-stop-before=ir-translator', '-o', '-'], text=True)
            body = prepared.split('define void @update(', 1)[1].split('define i16 @observe(', 1)[0]
            if variant in ('low', 'high', 'commuted'):
                assert 'store i8' in body and 'store i16' not in body, (variant, body)
            elif variant == 'two_updates':
                assert 'store i8' in body and 'store i16' in body, body
            else:
                assert 'store i8' not in body and 'store i16' in body, (variant, body)
            assembly = subprocess.check_output([*args, '-o', '-'], text=True)
            path.with_suffix('.s').write_text(assembly)
            assembly = re.sub(r'\bword\b', '8192', assembly).replace('8192+1', '8193')
            program = x.Program(assembly)
            rng = random.Random(247)
            for n in range(128):
                cpu = x.CPU(rng)
                old = rng.randrange(65536)
                value = (n * 521) & 65535
                cpu.mem[8192:8194] = old.to_bytes(2, 'little')
                cpu.write('de', value)
                sp, ix = cpu.sp, cpu.get('ix')
                mask = 0xff00 if high else 127 if variant == 'bits' else 255
                expected = (old & (65535 ^ mask)) | (value & mask)
                cpu.run(program, entry='update')
                assert int.from_bytes(cpu.mem[8192:8194], 'little') == expected, (variant, banks, allocator, n)
                assert cpu.sp == sp+2 and cpu.get('ix') == ix
                checks += 1
print(f'{checks} private-word update executions passed')
