"""Check scalar load routing, live accumulators and word assembly."""
import importlib.util
from pathlib import Path
import random
import subprocess
import sys

spec = importlib.util.spec_from_file_location(
    'execution', Path(__file__).with_name('z80-execution.py'))
x = importlib.util.module_from_spec(spec)
spec.loader.exec_module(x)
llc, source = sys.argv[1:]
checks = 0
for allocator in ('z80', 'greedy'):
    for banks in ('-alternate-regs', '+alternate-regs'):
        assembly = subprocess.check_output([
            llc, '-start-before=z80-machine-prera-opt', '-regalloc='+allocator,
            '-mattr='+banks, '-verify-machineinstrs', source, '-o', '-'], text=True)
        program = x.Program(assembly)
        for seed in range(32):
            for base in (0, 0xffff, 0xfffe, 0x30fe):
                for entry in ('scalar_stream', 'copied_post_stream', 'live_accumulator', 'word_assembly',
                              'copied_word_assembly', 'page_stream',
                              'mixed_page_stream', 'mixed_post_stream', 'separate_streams'):
                    cpu = x.CPU(random.Random(seed))
                    data = [cpu.mem[((base & 0xff00) | ((base+i)&255))
                                    if entry in ('page_stream', 'mixed_page_stream')
                                    else (base+i)&65535]
                            for i in range(4)]
                    cpu.put('de', base)
                    cpu.put('bc', 0x4000)
                    cpu.put('a', 17)
                    sp, ix = cpu.sp, cpu.get('ix')
                    cpu.run(program, entry=entry)
                    context = (allocator, banks, seed, base, entry)
                    if entry in ('scalar_stream', 'copied_post_stream', 'page_stream',
                                 'mixed_page_stream', 'mixed_post_stream'):
                        assert cpu.mem[0x4000] == data[2], context
                        if entry == 'copied_post_stream':
                            assert cpu.get('hl') == (base+3)&65535, context
                    elif entry == 'separate_streams':
                        assert cpu.mem[0x4000] == cpu.mem[(base+7)&65535], context
                    elif entry == 'live_accumulator':
                        assert cpu.get('a') == (17+sum(data[:3]))&255, context
                    else:
                        assert cpu.get('de') == data[0]+256*data[1], context
                        assert cpu.get('hl') == data[2]+256*data[3], context
                    assert cpu.sp == sp+2 and cpu.get('ix') == ix, context
                    checks += 1
print(f'{checks} scalar stream executions passed')
