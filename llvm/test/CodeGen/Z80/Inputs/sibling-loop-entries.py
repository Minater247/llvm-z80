"""Check independent stream cursors across conditional loop entries."""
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
for allocator in ('z80', 'greedy'):
    for banks in ('-alternate-regs', '+alternate-regs'):
        assembly = subprocess.check_output([
            llc, '-O2', '-start-before=z80-machine-early-opt',
            '-regalloc='+allocator, '-mattr='+banks,
            '-verify-machineinstrs', source, '-o', '-'], text=True)
        (directory / f'{allocator}{banks}.s').write_text(assembly)
        program = x.Program(assembly)
        for seed in range(16):
            for base in (0, 0xffff, 0xfff0, 0x30fe):
                for mode in (0, 1):
                    cpu = x.CPU(random.Random(seed))
                    stride = 1 if mode else 2
                    port = 16384 if mode else 16385
                    expected = cpu.mem[(base+7*stride) & 65535]
                    untouched = cpu.mem[port ^ 1]
                    cpu.put('de', base)
                    cpu.put('a', mode)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry='select_stream')
                    context = (allocator, banks, seed, base, mode)
                    assert cpu.mem[port] == expected, context
                    assert cpu.mem[port ^ 1] == untouched, context
                    assert cpu.get('hl') == (base+8*stride) & 65535, context
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                    checks += 1
print(f'{checks} sibling-loop executions passed')
