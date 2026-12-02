"""Check page increments, decrements and observations of the original word."""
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
for name, op, amount, saved in [('add', 'add', 256, False),
                               ('negative', 'add', -256, False),
                               ('subtract', 'sub', 256, False),
                               ('sub_negative', 'sub', -256, False),
                               ('keep_original', 'add', 256, True)]:
    text = original.replace('add i16 %cursor, 256', f'{op} i16 %cursor, {amount}')
    if saved:
        text = text.replace('  ret i16 %next',
            '  store volatile i16 %cursor, ptr inttoptr (i16 24576 to ptr)\n'
            '  ret i16 %next')
    path = directory/(name+'.ll')
    path.write_text(text)
    for allocator in ('z80', 'greedy'):
        for bank in ('-alternate-regs', '+alternate-regs'):
            assembly = subprocess.check_output([
                llc, '-regalloc='+allocator, '-mattr='+bank,
                '-verify-machineinstrs', str(path), '-o', '-'], text=True)
            program = x.Program(assembly)
            rng = random.Random(139)
            for high in (0, 0x3100, 0xff00):
                for low in range(256):
                    cpu = x.CPU(rng)
                    value = high | low
                    cpu.put('de', value)
                    expected = value + (amount if op == 'add' else -amount)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry='page_step')
                    assert cpu.get('hl') == (expected & 65535), (name, value)
                    if saved:
                        assert int.from_bytes(cpu.mem[24576:24578], 'little') == value
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix
                    checks += 1
print(f'{checks} page steps passed')
