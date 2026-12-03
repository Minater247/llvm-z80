"""Execute matching and differing high lanes through loop-carried copies."""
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
for name in ('equal', 'dead_low', 'carry', 'different_entry', 'different_backedge'):
    text = original
    if name == 'dead_low':
        text = text.replace('define i16 @equal_lanes() { ret i16 0 }',
                            'define i8 @equal_lanes() { ret i8 0 }')
        text = text.replace('%0.sub_low:r16 = COPY %1.sub_low',
                            'dead %0.sub_low:r16 = COPY %1.sub_low')
        text = text.replace('    %0.sub_low:r16 = INC8r %0.sub_low, implicit-def dead $f\n', '')
        text = text.replace('$hl = COPY %0', '$a = COPY %0.sub_high')
        text = text.replace('implicit $hl', 'implicit $a')
    elif name == 'carry':
        text = text.replace('INCL16 %1, implicit-def dead $f', 'INC16r %1')
    elif name == 'different_entry':
        text = text.replace('%2:r8 = LD8ri 3',
                            '%0.sub_high:r16 = INC8r %0.sub_high, implicit-def dead $f\n'
                            '    %2:r8 = LD8ri 3')
    elif name == 'different_backedge':
        text = text.replace('    %0:r16 = COPY %1\n',
                            '    %0:r16 = COPY %1\n'
                            '    %0.sub_high:r16 = INC8r %0.sub_high, implicit-def dead $f\n')
    path = directory/(name+'.mir')
    path.write_text(text)
    optimized = subprocess.check_output([
        llc, '-run-pass=z80-machine-prera-opt', '-verify-machineinstrs',
        str(path), '-o', '-'], text=True)
    exit_block = optimized.split('  bb.3:')[1]
    assert ('%0:r16 = COPY %1' in exit_block) == (name in ('equal', 'dead_low')), name
    if name == 'dead_low':
        assert 'dead %0:r16 = COPY %1' not in exit_block
    for allocator in ('z80', 'greedy'):
        for bank in ('-alternate-regs', '+alternate-regs'):
            assembly = subprocess.check_output([
                llc, '-start-before=z80-machine-prera-opt',
                '-regalloc='+allocator, '-mattr='+bank, '-verify-machineinstrs',
                str(path), '-o', '-'], text=True)
            (directory/(name+'-'+allocator+bank+'.s')).write_text(assembly)
            program = x.Program(assembly)
            rng = random.Random(239)
            for high in (0, 0x3100, 0xff00):
                for low in range(256):
                    cpu = x.CPU(rng)
                    value = high | low
                    cpu.put('de', value)
                    page = high
                    if name == 'carry':
                        page = ((value+2) & 65535) & 0xff00
                    elif name == 'different_backedge':
                        page = (high+256) & 65535
                    expected = page | ((low+4) & 255)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry='equal_lanes')
                    result = cpu.get('a') if name == 'dead_low' else cpu.get('hl')
                    if name == 'dead_low':
                        expected = high >> 8
                    assert result == expected, (name, value, result, expected)
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix
                    checks += 1
print(f'{checks} cursor-lane executions passed')
