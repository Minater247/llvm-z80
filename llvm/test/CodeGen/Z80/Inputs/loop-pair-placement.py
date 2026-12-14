"""Check both paths of a loop with competing uses of a fixed pair."""
from pathlib import Path
import random
import runpy
import subprocess
import sys

model = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
llc, source, variant = sys.argv[1:]
hot = Path(source).read_text()
cold = hot.replace("0x60000000", "0x01000000").replace("0x20000000", "0x7f000000")
absolute = hot.replace(
    "%3:r16 = LD16ri 512", "%3:r16 = LD16rm 100 :: (volatile load (s16))"
)


def compile_loop(mir, banks, repair):
    Path(variant).write_text(mir)
    assembly = subprocess.check_output(
        [
            llc,
            "-start-before=z80-regalloc",
            "-verify-machineinstrs",
            "-verify-regalloc",
            "-mattr=" + banks,
            "-z80-index-loop-regions=" + str(repair).lower(),
            variant,
            "-o",
            "-",
        ],
        text=True,
    )
    return model["Program"](assembly)


def execute(program, mask, src, fallback):
    cpu = model["CPU"](random.Random(mask))
    cpu.mem[512] = fallback
    dest = 0x60FC
    cpu.put("bc", src)
    cpu.put("de", dest)
    expected = []
    for i in range(4):
        copy = (mask >> i) & 1
        cpu.mem[src] = copy
        src = (src + 1) & 65535
        if copy:
            for _ in range(3):
                expected.append(cpu.mem[src])
                src = (src + 1) & 65535
        else:
            expected.append(fallback)
            if not fallback:
                break
    sp, ix = cpu.sp, cpu.get("ix")
    cpu.run(program, entry="copies")
    assert cpu.get("bc") == src
    assert cpu.get("de") == dest + len(expected)
    assert list(cpu.mem[dest : dest + len(expected)]) == expected
    assert cpu.sp == sp + 2 and cpu.get("ix") == ix
    return cpu.cycles


for banks in ("-alternate-regs", "+alternate-regs"):
    for mir in (hot, cold, absolute):
        before, after = (compile_loop(mir, banks, repair) for repair in (False, True))
        for src, fallback in ((0x20FC, 0xA5), (0xFFFA, 0xA5), (0xFFFA, 0)):
            for mask in range(16):
                args = (mask, src, fallback)
                delta = execute(after, *args) - execute(before, *args)
                # A cold LDIR cannot repay the boundary transfers. Moving an
                # absolute load from HL to BC would increase the loop size.
                if mir != hot:
                    assert delta == 0, (banks, mask, delta)
                elif mask == 15:
                    assert delta < 0, (banks, mask, delta)
