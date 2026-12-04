"""Check rematerialized constants and updated pointers across clobbering calls."""
import importlib.util
from pathlib import Path
import random
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
execution = importlib.util.module_from_spec(spec)
spec.loader.exec_module(execution)
assembly = Path(sys.argv[1]).read_text() + '''
clobber:
ld bc, 17185
ld de, 30292
ld hl, 22567
ld iy, 15432
ld a, 0
ret
'''
program = execution.Program(assembly)
rng = random.Random(17)
for value in range(256):
    for name, address in (('constant_copy', 4660), ('updated_pointer', 4661), ('constant_add', 4133)):
        cpu = execution.CPU(rng)
        cpu.mem[4660] = value ^ 255
        cpu.mem[address] = value
        sp, ix = cpu.sp, cpu.get('ix')
        cpu.run(program, entry=name)
        assert cpu.get('a') == value, (name, value)
        assert cpu.reads.count(address) == 1
        assert cpu.sp == sp + 2 and cpu.get('ix') == ix
        assert cpu.writes <= set(range(sp - 256, sp))
for low in range(256):
    for high in (0, 63, 255):
        cpu = execution.CPU(rng)
        cpu.alt['d'], cpu.alt['e'] = high, low
        expected = (high*256+low+1)&65535
        saved = {r: cpu.get(r) for r in ('bc','de','hl','ix','iy')}
        sp = cpu.sp
        cpu.run(program, entry='bank_bytes')
        assert cpu.get('a') == expected >> 8
        assert cpu.mem[8192] == expected & 255
        assert all(cpu.get(r) == v for r,v in saved.items())
        assert cpu.sp == sp+2
        assert cpu.writes <= set(range(sp-256,sp))|{8192}
for name in ('reuse_pair', 'live_pair'):
    for _ in range(64):
        cpu = execution.CPU(rng)
        saved = (cpu.alt['h'], cpu.alt['l'])
        sp = cpu.sp
        value = rng.randrange(65536)
        cpu.mem[1024:1026] = value.to_bytes(2, 'little')
        cpu.run(program, entry=name)
        assert int.from_bytes(cpu.mem[1026:1028], 'little') == value
        assert cpu.sp == sp + 2
        if name == 'live_pair':
            assert (cpu.alt['h'], cpu.alt['l']) == saved
print('1664 bank allocation executions passed')
