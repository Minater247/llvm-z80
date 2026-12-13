"""Execute all byte values through switch and branch-tree destinations."""
import importlib.util
from pathlib import Path
import random
import re
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
llc, source, directory = sys.argv[1:]
directory = Path(directory)
directory.mkdir(exist_ok=True)


def has_case(size, value):
    # Only the dense switch reaches its default exclusively through the guard.
    return value < size - 128 and (size == 254 or value % 11 != 0)


def large_switch(size):
    cases = []
    for value in range(-128, size - 128):
        if has_case(size, value):
            cases.append(f'    i8 {value}, label %case{value % 19}')
    handlers = [f'case{i}: ret i8 {i}' for i in range(2, 19)]
    return '\n'.join([
        f'define i8 @large{size}(i8 %x) minsize optsize {{',
        '  %field = and i8 %x, 7',
        '  switch i8 %x, label %default [', *cases, '  ]',
        'case0: %a = add i8 %x, %field',
        '  ret i8 %a',
        'case1: %b = xor i8 %x, %field',
        '  ret i8 %b',
        *handlers,
        'default: ret i8 253',
        '}', ''])


module = directory / 'dispatch.ll'
sizes = (252, 253, 254, 255)
module.write_text(Path(source).read_text() + '\n' +
                  ''.join(large_switch(size) for size in sizes))
source = str(module)
checks = 0
for allocator in ('z80', 'greedy'):
    for bank in (False, True):
        for enabled in (False, True):
            out = directory / f'{allocator}-{bank}-{enabled}.s'
            flags = [llc, '-regalloc='+allocator,
                     '-mattr='+('+' if bank else '-')+'alternate-regs',
                     '-z80-prepare-dispatch='+str(enabled).lower(),
                     '-verify-machineinstrs', source]
            subprocess.run([*flags, '-o', str(out)], check=True)
            if allocator == 'z80' and not bank:
                ir = out.with_suffix('.mir')
                subprocess.run([*flags, '-stop-before=ir-translator', '-o', str(ir)], check=True)
                assert ('dispatch.field' in ir.read_text()) == enabled
                branch = ir.read_text().split('@branch_dispatch(', 1)[1]
                entry = branch.split('br i1', 1)[0]
                assert ('lshr i8' in entry) != enabled
                for size in sizes:
                    large = ir.read_text().split(f'@large{size}(', 1)[1]
                    entry = large.split('switch i8', 1)[0]
                    assert ('and i8' in entry) != enabled
            assembly = out.read_text()
            tables = {}
            for line in assembly.splitlines():
                line = line.split(';', 1)[0].strip()
                if re.fullmatch(r'\.LJTI\d+_\d+:', line):
                    table = line[:-1]
                    tables[table] = []
                elif re.match(r'(?:dw|d16)\s', line):
                    tables[table].append(line.split()[1])
            lengths = [len(entries) for entries in tables.values()]
            assert 252 in lengths and 254 in lengths, lengths
            assert lengths.count(256) == 2, lengths
            addresses = {name: 0x8000 + i * 512 for i, name in enumerate(tables)}
            body = re.sub(r'^\s*(?:dw|d16)\s+.*$', '', assembly, flags=re.M)
            body = re.sub(r'(\bld\s+\w+,\s*)(\.LJTI\d+_\d+)',
                          lambda m: m[1]+str(addresses[m[2]]), body)
            program = x.Program(body)

            def new_cpu(command):
                cpu = x.CPU(random.Random(command))
                for name, entries in tables.items():
                    for i, target in enumerate(entries):
                        at = addresses[name] + i * 2
                        cpu.mem[at:at+2] = program.labels[target].to_bytes(2, 'little')
                return cpu

            for command in range(256):
                for size in sizes:
                    cpu = new_cpu(command)
                    cpu.put('e', command)
                    cpu.run(program, entry=f'large{size}')
                    value = command if command < 128 else command - 256
                    dest = value % 19
                    expected = (253 if not has_case(size, value)
                                else command + (command & 7) if dest == 0
                                else command ^ (command & 7) if dest == 1
                                else dest) & 255
                    assert cpu.get('a') == expected, (
                        allocator, bank, enabled, command, size, cpu.get('a'), expected)
                    checks += 1
                cpu = new_cpu(command)
                cpu.put('e', command)
                sp, ix = cpu.sp, cpu.get('ix')
                cpu.run(program, entry='dispatch')
                group, low, port = command >> 5, command & 3, (command >> 2) & 1
                expected = [command+low, command+low, command-low,
                            command^low, command+port, command-port,
                            command^port, command][group] & 255
                assert cpu.get('a') == expected, (allocator, bank, enabled, command)
                assert cpu.sp == sp + 2 and cpu.get('ix') == ix
                checks += 1
                cpu = x.CPU(random.Random(command))
                cpu.put('e', command)
                sp, ix = cpu.sp, cpu.get('ix')
                cpu.run(program, entry='branch_dispatch')
                channel, low = (command >> 4) & 3, command & 7
                expected = (command if command < 16 else
                            command + channel if command < 64 else
                            command - channel if command < 128 else
                            command + low if command < 192 else
                            command ^ low) & 255
                assert cpu.get('a') == expected, (
                    allocator, bank, enabled, command, 'branch')
                assert cpu.sp == sp + 2 and cpu.get('ix') == ix
                checks += 1
                cpu = x.CPU(random.Random(command))
                cpu.put('e', command)
                cpu.run(program, entry='split')
                group = command >> 4
                expected = (command if group in (5, 9) else 1 if group == 4
                            else 2 if group == 8 else 3 if group == 11 else 0)
                assert cpu.get('a') == expected, (
                    allocator, bank, enabled, command, 'split')
                checks += 1
print(f'{checks} dispatch executions passed')
