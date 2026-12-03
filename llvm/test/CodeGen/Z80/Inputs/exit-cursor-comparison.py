"""Check masked exit comparisons, wrapping updates and rejected translations."""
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
variants = [('forward', 'eq', 255, (4, 2), (252, 254), True),
            ('backward', 'ne', 255, (-4, -2), (4, 2), True),
            ('unequal', 'eq', 255, (4, 2), (252, 253), False),
            ('outside', 'eq', 255, (4, 2), (252, 510), False),
            ('ordering', 'ult', 255, (4, 2), (252, 254), False),
            ('bits', 'eq', 253, (4, 2), (252, 252), False)]
for name, predicate, mask, steps, limits, transformed in variants:
    text = original.replace('add i16 %a, 4', f'add i16 %a, {steps[0]}')
    text = text.replace('add i16 %b, 2', f'add i16 %b, {steps[1]}')
    text = text.replace('[ 252, %left ], [ 254, %right ]',
                        f'[ {limits[0]}, %left ], [ {limits[1]}, %right ]')
    text = text.replace('and i16 %old, 255', f'and i16 %old, {mask}')
    text = text.replace('icmp eq i16 %low, %limit',
                        f'icmp {predicate} i16 %low, %limit')
    path = directory/(name+'.ll')
    path.write_text(text)
    prepared = subprocess.check_output([
        llc, '-O2', '-stop-before=ir-translator', str(path), '-o', '-'], text=True)
    assert ('%cursor.test = ' in prepared) == transformed, (name, prepared)
    for allocator in ('z80', 'greedy'):
        for bank in ('-alternate-regs', '+alternate-regs'):
            assembly = subprocess.check_output([
                llc, '-O2', '-regalloc='+allocator, '-mattr='+bank,
                '-verify-machineinstrs', str(path), '-o', '-'], text=True)
            (directory/(name+'-'+allocator+bank+'.s')).write_text(assembly)
            program = x.Program(assembly)
            rng = random.Random(257)
            for high in (0, 0x3100, 0xff00):
                for low in range(256):
                    for choice in (0, 1):
                        cpu = x.CPU(rng)
                        value = high | low
                        cpu.mem[20480:20482] = value.to_bytes(2, 'little')
                        cpu.put('e', choice)
                        advance = (value+steps[choice]) & 65535
                        lhs, rhs = value & mask, limits[choice]
                        expected = {'eq': lhs == rhs, 'ne': lhs != rhs,
                                    'ult': lhs < rhs}[predicate]
                        sp, ix = cpu.sp, cpu.get('ix')
                        cpu.run(program, entry='test_exit')
                        assert cpu.get('a') == expected, (name, value, choice)
                        for address in (20482, 20484):
                            assert int.from_bytes(cpu.mem[address:address+2],
                                                  'little') == advance
                        assert cpu.sp == sp+2 and cpu.get('ix') == ix
                        checks += 1
print(f'{checks} merged exit comparisons passed')
