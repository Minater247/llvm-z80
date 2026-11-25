"""Execute separated variable-high lanes and local address constraints."""
import argparse
import importlib.util
import random
import subprocess
from pathlib import Path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--llc', required=True)
    parser.add_argument('--mir', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(exist_ok=True)
    spec = importlib.util.spec_from_file_location(
        'execution', Path(__file__).with_name('z80-execution.py'))
    execution = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(execution)
    count = 0
    for allocator in ('greedy', 'z80'):
        for bank in (False, True):
            assembly = subprocess.check_output([
                args.llc, '-start-before=z80-machine-prera-opt',
                '-regalloc=' + allocator, '-verify-machineinstrs',
                '-mattr=' + ('+' if bank else '-') + 'alternate-regs',
                str(args.mir), '-o', '-'], text=True)
            (args.work / (allocator + str(bank) + '.s')).write_text(assembly)
            program = execution.Program(assembly)
            rng = random.Random(924)
            for high in range(256):
                for low in (0, 127, 254, 255):
                    cpu = execution.CPU(rng)
                    pointer = high * 256 + low
                    # Keep the lookup away from the return address and saves,
                    # including wrap from the last address to the first page.
                    cpu.sp = ((high + 128) & 255) * 256 + 128
                    cpu.put('d', high)
                    cpu.put('c', low)
                    expected = cpu.mem[(pointer + 2) & 65535]
                    sp, ix, alt = cpu.sp, cpu.get('ix'), dict(cpu.alt)
                    cpu.run(program, entry='lookup')
                    assert cpu.get('hl') == pointer
                    assert cpu.get('a') == expected
                    assert cpu.sp == sp + 2 and cpu.get('ix') == ix
                    if not bank:
                        assert cpu.alt == alt
                    count += 1
                    cpu = execution.CPU(rng)
                    cpu.put('d', high)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry='constant_low')
                    assert cpu.get('hl') == high * 256 + 7 and cpu.get('a') == 7
                    assert cpu.sp == sp + 2 and cpu.get('ix') == ix
                    count += 1
                    cpu = execution.CPU(rng)
                    cpu.put('c', high)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry='fresh_word')
                    assert cpu.get('hl') == 2 * high
                    assert cpu.sp == sp + 2 and cpu.get('ix') == ix
                    count += 1
                    cpu = execution.CPU(rng)
                    cpu.put('e', high)
                    cpu.put('c', low)
                    expected = cpu.mem[0x4000 + low]
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry='shared_high')
                    assert cpu.get('a') == expected
                    assert cpu.reads.count(0x4000 + high) == (2 if high == low else 1)
                    assert cpu.reads.count(0x4000 + low) == (2 if high == low else 1)
                    assert cpu.sp == sp + 2 and cpu.get('ix') == ix
                    count += 1
    print(f'{count} independent-lane executions passed')


if __name__ == '__main__':
    main()
