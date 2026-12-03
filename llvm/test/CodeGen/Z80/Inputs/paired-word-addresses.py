"""Execute chunked and residual copies while both cursor cells remain live."""
import importlib.util
from pathlib import Path
import random
import sys
spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
program = x.Program(Path(sys.argv[1]).read_text())
rng = random.Random(197)
checks = 0
for count in range(256):
    for low in (0, 127, 255):
        cpu = x.CPU(rng)
        source, dest = 0x4000+low, 0x8000+low
        cpu.mem[0x3000:0x3002] = source.to_bytes(2, 'little')
        cpu.mem[0x3100:0x3102] = dest.to_bytes(2, 'little')
        expected = bytes(cpu.mem[source:source+count])
        cpu.put('iy', 0x3000)
        cpu.put('de', 0x3100)
        cpu.put('c', count)
        sp, ix = cpu.sp, cpu.get('ix')
        cpu.run(program, entry='stream')
        assert cpu.mem[dest:dest+count] == expected, (count, low)
        assert int.from_bytes(cpu.mem[0x3000:0x3002], 'little') == source+count
        assert int.from_bytes(cpu.mem[0x3100:0x3102], 'little') == dest+count
        assert cpu.sp == sp+2 and cpu.get('ix') == ix
        checks += 1
print(f'{checks} paired-word cursor executions passed')
