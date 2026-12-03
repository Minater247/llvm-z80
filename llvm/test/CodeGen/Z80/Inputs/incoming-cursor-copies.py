"""Check cursor equivalence on every loop-entry edge and before each update."""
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
for name in ('after', 'before', 'changed_edge', 'changed_prefix'):
    text = original
    step = '    %1:a16 = INCL16 %1, implicit-def dead $f\n'
    read = '    $a = LD8ap %0\n'
    if name == 'before':
        text = text.replace(step+read, read+step)
    elif name == 'changed_edge':
        text = text.replace('    %0:a16 = COPY %1\n',
            '    %0:a16 = COPY %1\n    %0:a16 = INC16r %0\n')
    elif name == 'changed_prefix':
        text = text.replace(step, '    %0:a16 = INC16r %0\n'+step)
    path = directory/(name+'.mir')
    path.write_text(text)
    optimized = subprocess.check_output([
        llc, '-run-pass=z80-machine-prera-opt', '-verify-machineinstrs',
        str(path), '-o', '-'], text=True)
    header = optimized.split('  bb.1:')[1].split('  bb.2:')[0]
    assert ('$a = LD8ap %1' in header) == (name in ('after', 'before')), name
    for allocator in ('z80', 'greedy'):
        for bank in ('-alternate-regs', '+alternate-regs'):
            assembly = subprocess.check_output([
                llc, '-start-before=z80-machine-prera-opt',
                '-regalloc='+allocator, '-mattr='+bank, '-verify-machineinstrs',
                str(path), '-o', '-'], text=True)
            program = x.Program(assembly)
            rng = random.Random(967)
            for high in (0, 0x3100, 0xff00):
                for low in range(256):
                    cpu = x.CPU(rng)
                    value = high | low
                    cpu.put('de', value)
                    old = high | ((low+2) & 255)
                    new = high | ((low+3) & 255)
                    if name in ('changed_edge', 'changed_prefix'):
                        old = (old+1) & 65535
                    expected = (cpu.mem[old]+cpu.mem[new]) & 255
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry='loop_copy')
                    assert cpu.get('a') == expected, (name, value, cpu.get('a'), expected)
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix
                    checks += 1
print(f'{checks} incoming cursor executions passed')
