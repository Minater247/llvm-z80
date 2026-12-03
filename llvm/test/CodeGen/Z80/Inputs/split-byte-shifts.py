"""Check byte-aligned shifts used by bitwise operations and wider observers."""
import importlib.util
from pathlib import Path
import random
import subprocess
import sys


def module(name):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name+'.py'))
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


llc, directory = sys.argv[1:]
directory = Path(directory)
directory.mkdir(exist_ok=True)
x, adl = module('z80-execution'), module('ez80-execution')
checks = 0
for width, target, CPU in [(16, 'z80', x.CPU), (24, 'ez80', adl.CPU)]:
    functions = []
    attrs = 'minsize optsize' if width == 16 else ''
    text = f'target triple = "{target}"\n'
    for shift in ('shl', 'lshr', 'ashr'):
        for count in range(8, width, 8):
            for op in ('and', 'or', 'xor'):
                name = f'{shift}{count}_{op}'
                functions.append((name, shift, count, op))
                text += f'''define i{width} @{name}(i{width} %x, i{width} %y) {attrs} {{
  %shifted = {shift} i{width} %y, {count}
  store volatile i{width} %shifted, ptr inttoptr (i{width} 20480 to ptr)
  %r = {op} i{width} %x, %shifted
  ret i{width} %r
}}
'''
    source = directory/(target+'.ll')
    source.write_text(text)
    mask = (1 << width)-1
    edges = [0, 1, 127, 128, 255, 256, 65535, 1 << (width-1), mask]
    rng = random.Random(16124)
    inputs = [(a, b) for a in edges for b in edges]
    inputs += [(rng.randrange(mask+1), rng.randrange(mask+1)) for _ in range(256)]
    for allocator in ('z80', 'greedy'):
        for bank in ('-alternate-regs', '+alternate-regs'):
            assembly = subprocess.check_output([
                llc, '-O2', '-verify-machineinstrs', '-regalloc='+allocator,
                '-mattr='+bank, str(source), '-o', '-'], text=True)
            (directory/(target+'-'+allocator+bank+'.s')).write_text(assembly)
            program = x.Program(assembly)
            for a, b in inputs:
                for name, shift, count, op in functions:
                    signed = b-(1 << width) if b & (1 << (width-1)) else b
                    shifted = (b << count if shift == 'shl' else
                               signed >> count if shift == 'ashr' else b >> count) & mask
                    expected = {'and': a & shifted, 'or': a | shifted,
                                'xor': a ^ shifted}[op]
                    cpu = CPU(rng)
                    sp, ix = cpu.sp, cpu.get('ix')
                    if width == 24:
                        cpu.store(sp, 0x654321, 3)
                        cpu.store(sp+3, a, 3)
                        cpu.store(sp+6, b, 3)
                    else:
                        cpu.put('de', a)
                        cpu.put('bc', b)
                    cpu.writes.clear()
                    cpu.run(program, name)
                    context = (width, allocator, bank, name, a, b)
                    assert cpu.get('hl') == expected, context
                    stored = sum(cpu.mem[20480+i] << (8*i) for i in range(width//8))
                    assert stored == shifted, context
                    assert cpu.sp == sp+width//8 and cpu.get('ix') == ix, context
                    assert cpu.writes <= set(range(sp-256, sp)) | set(range(20480, 20480+width//8)), context
                    checks += 1
print(f'{checks} split-byte shift executions passed')
