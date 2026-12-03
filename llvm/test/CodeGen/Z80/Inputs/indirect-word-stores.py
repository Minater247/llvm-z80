"""Execute word stores through BC/DE, checking byte order and preserved state."""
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

class CPU(x.CPU):
    def write(self, operand, value, width=1):
        if operand.startswith('(') and operand != '(sp)':
            self.stores.append((self.addr(operand), value & 255))
        super().write(operand, value, width)

checks = 0
for pointer in ('bc', 'de'):
    for source in ('bc', 'de', 'hl', 'ix', 'iy'):
        for preserve_a in (False, True):
            text = original.replace('LD88pr $bc, $hl',
                                    f'LD88pr ${pointer}, ${source}')
            if not preserve_a:
                text = text.replace('implicit $af,', 'implicit $f,')
            path = directory/f'{pointer}-{source}-{preserve_a}.mir'
            path.write_text(text)
            assembly = subprocess.check_output([
                llc, '-start-before=post-ra-pseudos', '-verify-machineinstrs',
                str(path), '-o', '-'], text=True)
            program = x.Program(assembly)
            rng = random.Random(289)
            for page in (0, 0x3100, 0xff00):
                for low in range(256):
                    cpu = CPU(rng)
                    cpu.stores = []
                    address = page | low
                    cpu.put(pointer, address)
                    saved = {r: cpu.get(r) for r in ('af','bc','de','hl','ix','iy')}
                    value = cpu.get(source)
                    sp = cpu.sp
                    cpu.run(program, entry='store_pair')
                    assert cpu.stores == [(address, value & 255),
                                          ((address+1) & 65535, value >> 8)]
                    for reg, before in saved.items():
                        mask = 255 if reg == 'af' and not preserve_a else 65535
                        assert cpu.get(reg) & mask == before & mask, (pointer,source,reg)
                    assert cpu.sp == sp+2
                    checks += 1
print(f'{checks} indirect word-store executions passed')

# ADL addresses use full-width increments while storing a sixteen-bit value.
for pointer in ('ubc', 'ude'):
    for source in ('bc', 'de', 'hl', 'ix', 'iy'):
        text = original.replace('target triple = "z80"', 'target triple = "ez80"')
        text = text.replace('liveins: $af, $bc, $de, $hl, $ix, $iy',
                            'liveins: $af, $ubc, $ude, $uhl, $uix, $uiy')
        text = text.replace('LD88pr $bc, $hl', f'LD88pr ${pointer}, ${source}')
        text = text.replace('RET16', 'RET24').replace('$sps', '$spl')
        path = directory/f'{pointer}-{source}.mir'
        path.write_text(text)
        subprocess.run([llc, '-run-pass=post-ra-pseudos', '-verify-machineinstrs',
                        str(path), '-o', str(path)+'.out'], check=True)
