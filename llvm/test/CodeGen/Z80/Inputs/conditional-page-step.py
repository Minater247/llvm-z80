"""Check conditional page arithmetic, shared conditions and wrapped pages."""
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
for name in ('add', 'sub', 'commute', 'shared', 'less'):
    text = original
    if name == 'sub':
        text = text.replace('add i16 %cursor, %amount', 'sub i16 %cursor, %amount')
    elif name == 'commute':
        text = text.replace('add i16 %cursor, %amount', 'add i16 %amount, %cursor')
    elif name == 'shared':
        text = text.replace('  ret i16 %result',
            '  store volatile i16 %amount, ptr inttoptr (i16 24576 to ptr)\n'
            '  ret i16 %result')
    elif name == 'less':
        text = text.replace('icmp eq i16 %test, 0', 'icmp ult i16 %test, 256')
    path = directory/(name+'.ll')
    path.write_text(text)
    for allocator in ('z80', 'greedy'):
        for banks in ('-alternate-regs', '+alternate-regs'):
            assembly = subprocess.check_output([
                llc, '-regalloc='+allocator, '-mattr='+banks,
                '-verify-machineinstrs', str(path), '-o', '-'], text=True)
            (directory/(name+'-'+allocator+banks+'.s')).write_text(assembly)
            program = x.Program(assembly)
            rng = random.Random(581)
            for high in (0, 0x3100, 0xff00):
                for low in range(256):
                    for test in (0, 1, 255, 256, 65535):
                        cpu = x.CPU(rng)
                        cursor = high | low
                        cpu.put('de', cursor)
                        cpu.put('bc', test)
                        condition = test < 256 if name == 'less' else test == 0
                        amount = 256 * condition
                        result = cursor - amount if name == 'sub' else cursor + amount
                        sp, ix = cpu.sp, cpu.get('ix')
                        cpu.run(program, entry='page_step')
                        context = (name, allocator, banks, cursor, test)
                        assert cpu.get('hl') == (result & 65535), context
                        if name == 'shared':
                            assert int.from_bytes(cpu.mem[24576:24578], 'little') == amount, context
                        assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                        checks += 1
print(f'{checks} conditional page steps passed')
