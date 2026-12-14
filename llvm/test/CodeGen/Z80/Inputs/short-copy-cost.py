"""Check the least expensive legal short copy for each size and objective."""
from pathlib import Path
import random
import runpy
import subprocess
import sys

model = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
llc, nm, source, obj = sys.argv[1:]


def best_cost(n, size):
    # The source arrives in BC and both end addresses are dead. Each block
    # instruction needs two moves into HL. The last scalar byte needs no
    # increments. The repeated instruction loads BC and ends with a short step.
    scalar = (4 * n - 2, 26 * n - 12)
    steps = (2 + 2 * n, 8 + 16 * n)
    repeat = (2 + 3 + 2, 8 + 10 + 21 * n - 5)
    choices = (scalar, steps, repeat)
    return min(choices, key=lambda cost: cost if size else cost[::-1])


# Subtract an empty leaf with the same attributes to exclude frame setup
# and return from the execution and object size measurements.
for banks in ("-alternate-regs", "+alternate-regs"):
    args = [llc, "-verify-regalloc", "-verify-machineinstrs", "-mattr=" + banks, source]
    program = model["Program"](subprocess.check_output(args + ["-o", "-"], text=True))
    subprocess.run(args + ["-filetype=obj", "-o", obj], check=True)
    symbols = subprocess.check_output([nm, "-S", "--defined-only", obj], text=True)
    sizes = {}
    for line in symbols.splitlines():
        fields = line.split()
        if len(fields) == 4 and fields[2] == "T":
            sizes[fields[3]] = int(fields[1], 16)

    for size in (False, True):
        prefix = "small" if size else "fast"
        empty = prefix + "0"
        frame = model["CPU"](random.Random(0))
        frame.run(program, entry=empty)
        for n in range(1, 7):
            name = prefix + str(n)
            for src in (0x20FE, 0xFFFE):
                cpu = model["CPU"](random.Random(n))
                cpu.put("bc", src)
                cpu.put("de", 0x60FE)
                expected = [cpu.mem[(src + i) & 65535] for i in range(n)]
                cpu.run(program, entry=name)
                assert list(cpu.mem[0x60FE : 0x60FE + n]) == expected
                actual = (sizes[name] - sizes[empty], cpu.cycles - frame.cycles)
                assert actual == best_cost(n, size), (banks, name, actual, best_cost(n, size))
