"""Check cursor copies that agree, diverge, or update only one byte."""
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
for variant in ('equal', 'word', 'low', 'high'):
    text = original
    if variant != 'equal':
        step = ('%1:r16 = INC16r %1' if variant == 'word' else
                f'%1.sub_{variant}:r16 = INC8r %1.sub_{variant}, '
                'implicit-def dead $f')
        text = text.replace('    %1:r16 = INC16r %1\n', '')
        text = text.replace('    $a = LD8ap %0',
                            '    '+step+'\n    $a = LD8ap %0')
    path = directory/(variant+'.mir')
    path.write_text(text)
    for banks in ('-alternate-regs', '+alternate-regs'):
        assembly = subprocess.check_output([
            llc, '-start-before=z80-regalloc', '-mattr='+banks,
            '-verify-machineinstrs', str(path), '-o', '-'], text=True)
        program = x.Program(assembly)
        rng = random.Random(117)
        for page in (0, 0x2700, 0xfe00, 0xff00):
            for low in range(256):
                address = page+low
                next_address = ((address+256)&65535 if variant == 'high'
                                else page+((low+1)&255) if variant == 'low'
                                else (address+1)&65535)
                cpu = x.CPU(rng)
                expected = cpu.mem[next_address if variant == 'equal' else address]
                initial = cpu.mem[address]
                sp, ix = cpu.sp, cpu.get('ix')
                cpu.put('de', address)
                cpu.run(program, entry='equal_cursors')
                context = (variant, banks, address)
                assert cpu.get('a') == expected, context
                assert cpu.mem[address] == initial, context
                if variant != 'equal':
                    assert cpu.mem[next_address] == initial, context
                assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                checks += 1
print(f'{checks} coalesced-cursor executions passed')
