"""Check both paths of a loop with competing uses of a fixed pair."""
from pathlib import Path
import random
import runpy
import subprocess
import sys

model = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
llc, nm, source, variant = sys.argv[1:]
hot = Path(source).read_text()
distinct = hot.replace("$hl = LD16ri 512", "$hl = LD16ri 513")
cold = hot.replace("0x60000000", "0x01000000").replace("0x20000000", "0x7f000000")
absolute = hot.replace(
    "%3:r16 = LD16ri 512", "%3:r16 = LD16rm 100 :: (volatile load (s16))"
)


def compile_loop(mir, banks, repair):
    Path(variant).write_text(mir)
    args = [
        llc,
        "-start-before=z80-regalloc",
        "-verify-machineinstrs",
        "-verify-regalloc",
        "-mattr=" + banks,
        "-z80-index-loop-regions=" + str(repair).lower(),
        variant,
    ]
    assembly = subprocess.check_output(args + ["-o", "-"], text=True)
    obj = variant + ".o"
    subprocess.run(args + ["-filetype=obj", "-o", obj], check=True)
    symbols = subprocess.check_output([nm, "-S", "--defined-only", obj], text=True)
    size = next(int(line.split()[1], 16) for line in symbols.splitlines()
                if line.endswith(" T copies"))
    return model["Program"](assembly), size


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


def profile(copies, early):
    # Supply only the edge counts. All permutations with those counts share
    # one compilation. An early exit skips the latch on the final iteration.
    total = copies + 1 if early else 4
    weight = round(0x80000000 * copies / total)
    mir = hot.replace(
        "%bb.2(0x60000000), %bb.3(0x20000000)",
        f"%bb.2(0x{weight:08x}), %bb.3(0x{0x80000000 - weight:08x})",
    )
    return mir.replace(
        "%bb.4(0x78000000), %bb.5(0x08000000)",
        "%bb.4(0), %bb.5(1)" if early else "%bb.4(1), %bb.5(0)",
    ).replace(
        "%bb.1(0x78000000), %bb.5(0x08000000)",
        "%bb.1(1), %bb.5(0)" if early else "%bb.1(3), %bb.5(1)",
    )


def best_cost(copies, early, mir=hot):
    # Each choice gives the bytes outside the common code, setup cycles,
    # cycles per copy and cycles to reload the fallback address. With the
    # cursor in BC, only scalar copies preserve the constant in HL.
    reload_hl = 16 if mir == absolute else 10
    # A direct word load into BC needs an extra prefix. A different
    # constant takes the same space in either pair.
    bc_bytes, reload_bc = (4, 20) if mir == absolute else (3, 10)
    choices = [
        (4 + 5 + bc_bytes, 16, 10 + 2 * 21 + 16, reload_bc),
        (4 + 6 + bc_bytes, 16, 3 * 16, reload_bc),
        (4 + 5 + 3, 0, 16 + 10 + 2 * 21 + 16, reload_hl),
        (4 + 6 + 3, 0, 16 + 3 * 16, reload_hl),
    ]
    if mir in (absolute, distinct):
        choices.append((12 + 3, 0, 3 * 26, reload_hl))
    else:
        choices.append((12, 0, 3 * 26, 0))
    skips = 1 if early else 4 - copies
    # The conditional jump costs seven cycles on fallthrough and twelve
    # when taken. The extra jump can follow either arm or the latch.
    branches = min(
        7 * copies + (12 + 12) * skips + 7 * early,
        (12 + 12) * copies + (7 + 7) * skips + 5 * early,
        (7 + 12) * copies + (12 + 7) * skips + 5 * early,
        7 * copies + 12 * skips + (7 if early else 12 * skips + 12),
    )
    # The frame and initialization cost 105 cycles. Each header costs 17,
    # the fallback body costs 24 and the final latch falls through.
    common = 105 + 17 * (copies + skips) + 24 * skips + branches
    common += 20 * copies if early else 4 * 20 - 5
    return min(
        (37 + size, common + setup + copy * copies + reload * skips)
        for size, setup, copy, reload in choices
    )


def check_profiles(banks):
    for early in (False, True):
        for copies in range(4 if early else 5):
            program, size = compile_loop(profile(copies, early), banks, True)
            expected = best_cost(copies, early)
            for mask in range(16):
                if early:
                    if (mask & ((2 << copies) - 1)) != (1 << copies) - 1:
                        continue
                elif bin(mask).count("1") != copies:
                    continue
                for src in (0x20FC, 0xFFFA):
                    cycles = execute(program, mask, src, 0 if early else 0xA5)
                    assert (size, cycles) == expected, (
                        banks, copies, early, mask, size, cycles, expected
                    )


for banks in ("-alternate-regs", "+alternate-regs"):
    check_profiles(banks)
    # Also run inputs that disagree with the profile. Neither a different
    # constant nor a volatile address load can reuse the initial HL value.
    for mir in (hot, cold, distinct, absolute):
        program, size = compile_loop(mir, banks, True)
        copies = 0 if mir == cold else 3
        expected = best_cost(copies, False, mir)
        for mask in range(16):
            execute(program, mask, 0xFFFA, 0)
            cycles = execute(program, mask, 0xFFFA, 0xA5)
            if bin(mask).count("1") == copies:
                assert (size, cycles) == expected, (banks, mask, size, cycles, expected)

    before, after = (compile_loop(distinct, banks, repair) for repair in (False, True))
    args = (15, 0x20FC, 0xA5)
    assert after[1] <= before[1]
    assert execute(after[0], *args) < execute(before[0], *args)
