"""Check page-local comparisons across wrapping updates and mask boundaries."""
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
variants = [('forward', 'eq', 255, 2, 254, True),
            ('backward', 'ne', 255, -2, 2, True),
            ('small_page', 'eq', 15, 3, 13, True),
            ('outside', 'eq', 255, 2, 510, False),
            ('ordering', 'ult', 255, 2, 254, False),
            ('bits', 'eq', 253, 2, 252, False)]
for name, predicate, mask, step, limit, transformed in variants:
    text = original.replace('add nsw i16 %base, 2', f'add i16 %base, {step}')
    text = text.replace('and i16 %base, -256', f'and i16 %base, {~mask}')
    text = text.replace('and i16 %advance, 255', f'and i16 %advance, {mask}')
    text = text.replace('and i16 %base, 255', f'and i16 %base, {mask}')
    text = text.replace('icmp eq i16 %old, 254',
                        f'icmp {predicate} i16 %old, {limit}')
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
            program = x.Program(assembly)
            rng = random.Random(257)
            for high in (0, 0x3100, 0x7f00, 0xff00):
                for low in range(256):
                    cpu = x.CPU(rng)
                    value = high | low
                    cpu.mem[20480:20482] = value.to_bytes(2, 'little')
                    advance = (value & ~mask) | ((value+step) & mask)
                    lhs = value & mask
                    expected = {'eq': lhs == limit, 'ne': lhs != limit,
                                'ult': lhs < limit}[predicate]
                    result = (advance + (256 if expected else 0)) & 65535
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry='page_test')
                    assert cpu.get('a') == expected, (name, value)
                    assert int.from_bytes(cpu.mem[20482:20484], 'little') == advance
                    assert int.from_bytes(cpu.mem[20484:20486], 'little') == result
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix
                    checks += 1
print(f'{checks} page cursor comparisons passed')

next_lines = """  %advance = add nsw i16 %base, 2
  %low = and i16 %advance, 255
  %next = or disjoint i16 %high, %low
  store volatile i16 %next, ptr inttoptr (i16 20482 to ptr)
"""
late = original.replace(next_lines, '').replace(
    '  %carry = ', next_lines + '  %carry = ')
other_base = original.replace(
    '  %high = and i16 %base, -256',
    '  %other = load volatile i16, ptr inttoptr (i16 20486 to ptr)\n'
    '  %high = and i16 %other, -256')
not_live = original.replace('add i16 %next, %carry', 'add i16 %base, %carry')
for name, text in [('late', late), ('other_base', other_base), ('not_live', not_live)]:
    path = directory/(name+'.ll')
    path.write_text(text)
    prepared = subprocess.check_output([
        llc, '-O2', '-stop-before=ir-translator', str(path), '-o', '-'], text=True)
    assert '%cursor.test = ' not in prepared, (name, prepared)
