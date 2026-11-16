"""Check loop cursor placement around calls and occupied address registers."""
import importlib.util
from pathlib import Path
import random
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
assembly = Path(sys.argv[1]).read_text() + '''
address_scratch:
 ld hl, 4660
 xor a
 ret
'''
program = x.Program(assembly)
for name in ('cursor_regions', 'occupied_address', 'sibling_addresses'):
    for seed in range(32):
        for base in (0, 0xffff, 0xfff0, 0x30fe):
            cpu = x.CPU(random.Random(seed))
            expected = cpu.mem[(base+31)&65535]
            cpu.put('de', base)
            cpu.put('a', seed & 1)
            expected_second = expected if name == 'sibling_addresses' and not (seed & 1) else cpu.mem[16385]
            sp, ix = cpu.sp, cpu.get('ix')
            cpu.run(program, entry=name)
            assert cpu.mem[16384] == expected, (name, seed, base)
            assert cpu.mem[16385] == expected_second, (name, seed, base)
            assert cpu.get('hl') == (base+32)&65535, (seed, base)
            assert cpu.sp == sp+2 and cpu.get('ix') == ix
print('384 index-cursor region executions passed')
