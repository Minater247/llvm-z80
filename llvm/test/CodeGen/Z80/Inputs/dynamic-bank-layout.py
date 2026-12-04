"""Execute independent private call chains with competing alternate-pair uses."""
import importlib.util
from pathlib import Path
import random
import re
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
execution = importlib.util.module_from_spec(spec)
spec.loader.exec_module(execution)

class TraceCPU(execution.CPU):
    def __init__(self, seed, watched):
        super().__init__(random.Random(seed))
        self.watched = watched
        self.trace = []

    def write(self, operand, value, width=1):
        if operand.startswith('(') and self.addr(operand) in self.watched:
            self.trace.append((self.addr(operand), value))
        super().write(operand, value, width)


cases = [('write', '', 'hl'), ('read', '', 'bc'),
         ('read', 'c_alt', 'de'), ('read', 'hl_alt,de_alt,bc_alt', None)]


def chain(i, operation, clobbers):
    pointer = 'ptr %ptr'
    port = f'ptr inttoptr (i16 {10000 + i} to ptr)'
    dest, src = (pointer, port) if operation == 'write' else (port, pointer)
    effects = ','.join('~{' + r + '}' for r in clobbers.split(',') if r)
    hook = ''
    if effects:
        # The helper modifies the register even when only its low byte is live.
        hook = f'''define internal fastcc void @hook{i}() noinline {{
  call void asm sideeffect "exx\\0Ald c, 91\\0Aexx", "{effects}"()
  ret void
}}
'''
    return f'''@word{i} = internal global i16 0
{hook}
define internal fastcc void @step{i}() noinline {{
  %old = load i16, ptr @word{i}
  %ptr = inttoptr i16 %old to ptr
  store volatile i8 17, {dest}
  %v = load volatile i8, {src}
  store volatile i8 %v, {dest}
  store volatile i8 19, {dest}
  %next = add i16 %old, 1
  store i16 %next, ptr @word{i}
  ret void
}}
define internal fastcc void @group{i}() noinline {{
  call fastcc void @step{i}()
  call fastcc void @step{i}()
  ret void
}}
define void @run{i}() {{
  call fastcc void @group{i}()
  {f'call fastcc void @hook{i}()' if effects else ''}
  call fastcc void @group{i}()
  ret void
}}
'''


module = 'target triple = "z80"\n' + ''.join(
    chain(i, operation, clobbers) for i, (operation, clobbers, _) in enumerate(cases))
for enabled in (False, True):
    flags = [sys.argv[1], '-O2', '-verify-machineinstrs',
             '-mattr=' + ('+' if enabled else '-') + 'alternate-regs', '-o', '-', '-']
    mir = subprocess.check_output(flags + ['-stop-before=ir-translator'], input=module, text=True)
    asm = subprocess.check_output(flags, input=module, text=True)
    for i, (_, _, expected) in enumerate(cases):
        match = re.search(r'define internal [^\n]+ @step' + str(i) + r'\([^\n]* #(\d+)', mir)
        attrs = re.search(r'attributes #' + match[1] + r' = \{([^\n]*)', mir)[1]
        if enabled and expected:
            assert f'"z80-state-bank"="{expected}"' in attrs, (i, attrs)
        else:
            assert '"z80-bank-layout"' not in attrs, (i, attrs)
        asm = re.sub(r'\bword' + str(i) + r'\b', str(8192 + 2*i), asm)

    program = execution.Program(asm)
    for i, (operation, _, _) in enumerate(cases):
        for start in (0x41fd, 0x60ff):
            state, port = 8192 + 2*i, 10000 + i
            writing = operation == 'write'
            cpu = TraceCPU(start, range(start, start+4) if writing else (port,))
            expected_writes = []
            for address in range(start, start+4):
                dest, src = (address, port) if writing else (port, address)
                expected_writes.extend((dest, v) for v in (17, cpu.mem[src], 19))
            cpu.mem[state:state+2] = start.to_bytes(2, 'little')
            sp = cpu.sp
            cpu.run(program, entry=f'run{i}')
            assert int.from_bytes(cpu.mem[state:state+2], 'little') == start + 4
            assert cpu.sp == sp + 2
            assert cpu.trace == expected_writes


def address_helper(name, stores):
    body = '\n'.join(f'  store volatile i8 {value}, ptr inttoptr (i16 {address} to ptr)'
                     for address, value in stores)
    return f'define internal fastcc void @{name}() noinline {{\n{body}\n  ret void\n}}'


ports = (16389, 20611, 24577)
helpers = {}
for name, order in [('forward', ports), ('backward', ports[::-1])]:
    helpers[name] = [(address, 20*i + j) for i, address in enumerate(order)
                     for j in range(4-i)]
calls = list(helpers) * 3
ir = '\n'.join(['target triple = "z80"',
                *(address_helper(name, stores) for name, stores in helpers.items()),
                'define void @dispatch() {',
                *(f'call fastcc void @{name}()' for name in calls), 'ret void', '}'])
flags = [sys.argv[1], '-O2', '-mattr=+alternate-regs', '-verify-machineinstrs', '-o', '-', '-']
mir = subprocess.check_output(flags + ['-stop-before=ir-translator'], input=ir, text=True)
layouts = []
for name in helpers:
    attr = re.search(r'define internal fastcc void @' + name + r'\([^\n]* #(\d+)', mir)[1]
    text = re.search(r'attributes #' + attr + r' = \{([^\n]*)', mir)[1]
    addresses = re.search(r'"z80-address-arguments"="([0-9,]+)"', text)[1]
    layout = re.search(r'"z80-bank-layout"="([a-z,]+)"', text)[1]
    layouts.append(dict(zip(map(int, addresses.split(',')), layout.split(','))))
assert layouts[0] == layouts[1], layouts
assert set(layouts[0].values()) == {'bc', 'de', 'hl'}
asm = subprocess.check_output(flags, input=ir, text=True)
cpu = TraceCPU(7, ports)
cpu.run(execution.Program(asm), entry='dispatch')
assert cpu.trace == [store for name in calls for store in helpers[name]]


def increment(word, index):
    return f'''  %old{index} = load i16, ptr @{word}
  %next{index} = add i16 %old{index}, 1
  store i16 %next{index}, ptr @{word}'''


for words in [('cold', 'hot'), ('hot', 'cold')]:
    ir = '\n'.join(['target triple = "z80"',
                    *(f'@{word} = internal global i16 0' for word in words),
                    'define internal fastcc void @step() noinline {',
                    *(increment(word, i) for i, word in enumerate(['hot', 'cold', 'hot'])),
                    'ret void', '}', 'define void @dispatch() {',
                    *(['call fastcc void @step()'] * 4), 'ret void', '}'])
    mir = subprocess.check_output(flags + ['-stop-before=ir-translator'], input=ir, text=True)
    step = re.search(r'define internal [^\n]*@step\([^\n]*?\).*?\n  }', mir, re.S)[0]
    assert '@cold' in step and '@hot' not in step, step
    asm = subprocess.check_output(flags, input=ir, text=True)
    for word, address in [('hot', 12288), ('cold', 12290)]:
        asm = re.sub(r'\b' + word + r'\b', str(address), asm)
    cpu = TraceCPU(13, ())
    cpu.mem[12288:12292] = bytes(4)
    cpu.run(execution.Program(asm), entry='dispatch')
    assert list(cpu.mem[12288:12292]) == [8, 0, 4, 0]


for selected in ('left', 'right'):
    weights = (100, 1) if selected == 'left' else (1, 100)
    ir = '\n'.join(['target triple = "z80"',
                    '@left = internal global i16 0', '@right = internal global i16 0',
                    'define internal fastcc void @step(i1 %side) noinline {',
                    'br i1 %side, label %a, label %b, !prof !0',
                    'a:', increment('left', 0), 'ret void',
                    'b:', increment('right', 1), 'ret void', '}',
                    'define void @dispatch(i1 %side) {',
                    *(['call fastcc void @step(i1 %side)'] * 4), 'ret void', '}',
                    f'!0 = !{{!"branch_weights", i32 {weights[0]}, i32 {weights[1]}}}'])
    mir = subprocess.check_output(flags + ['-stop-before=ir-translator'], input=ir, text=True)
    step = re.search(r'define internal [^\n]*@step\([^\n]*?\).*?\n  }', mir, re.S)[0]
    assert ('@left' in step) == (selected == 'right'), step
    assert ('@right' in step) == (selected == 'left'), step
