"""Check accumulator placement with live operands, carry and overlapping lanes."""

import random
import runpy
import sys
from pathlib import Path

model = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
program = model["Program"](Path(sys.argv[1]).read_text())
for seed in range(256):
    cpu = model["CPU"](random.Random(seed))
    x, y = seed, cpu.mem[200]
    high = cpu.get("d")
    for entry, expected in (
        ("sum", x + y),
        ("carry", x + y + 1),
        ("mask", x & y),
        ("merge", x | y),
        ("subtract", x - y),
        ("reuse", x + y),
        ("clobbered", x + y),
        ("lane", x ^ y),
    ):
        cpu = model["CPU"](random.Random(seed))
        cpu.put("e", x)
        cpu.run(program, entry=entry)
        assert cpu.mem[100] == expected & 255, (entry, x, y)
        if entry == "reuse":
            assert cpu.mem[102] == y
        if entry == "lane":
            assert cpu.mem[102] == high
        assert cpu.sp == 0xF002
