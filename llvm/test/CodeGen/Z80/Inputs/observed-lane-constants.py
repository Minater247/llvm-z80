"""Check lane constants across whole-word observations and independent exits."""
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
original = Path(source).read_text()
checks = 0
for variant in ('terminal', 'observed', 'backedge'):
    text = original
    if variant == 'observed':
        text = text.replace('    LD16mr 16386, %0\n'
                            '    undef %0.sub_high:r16 = LD8ri 1\n',
                            '    %0.sub_high:r16 = LD8ri 1\n'
                            '    LD16mr 16386, %0\n')
    elif variant == 'backedge':
        text = text.replace('    %2:r8 = DEC8r %2, implicit-def $f',
                            '    %0.sub_high:r16 = LD8ri 1\n'
                            '    %2:r8 = DEC8r %2, implicit-def $f')
    path = directory/(variant+'.mir')
    path.write_text(text)
    optimized = subprocess.check_output([
        llc, '-run-pass=z80-machine-prera-opt', '-verify-machineinstrs',
        str(path), '-o', '-'], text=True)
    assert ('sub_high:r16 = LD8ri 1' not in optimized.split('body:')[1]) == (variant == 'terminal')
    for allocator in ('z80', 'greedy'):
        for banks in ('-alternate-regs', '+alternate-regs'):
            assembly = subprocess.check_output([
                llc, '-start-before=z80-machine-prera-opt',
                '-regalloc='+allocator, '-mattr='+banks, '-verify-machineinstrs',
                str(path), '-o', '-'], text=True)
            program = x.Program(assembly)
            rng = random.Random(971)
            for run in range(256):
                cpu = x.CPU(rng)
                original_bytes = cpu.mem[16384:16388]
                cpu.put('e', run)
                sp, ix = cpu.sp, cpu.get('ix')
                cpu.run(program, entry='lane_result')
                context = (variant, allocator, banks, run)
                assert cpu.get('a') == (run & 1), context
                if run & 1:
                    first = 258 if variant == 'backedge' else 2
                    last = 3 if variant == 'terminal' else 259
                    expected = first.to_bytes(2, 'little')+last.to_bytes(2, 'little')
                    assert cpu.mem[16384:16388] == expected, context
                else:
                    assert cpu.mem[16384:16388] == original_bytes, context
                assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                checks += 1
print(f'{checks} observed-lane executions passed')
