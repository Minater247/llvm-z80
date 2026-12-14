"""Check the byte and word results under different levels of register pressure."""

import random
import runpy
import sys
from pathlib import Path

model = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
program = model["Program"](Path(sys.argv[1]).read_text())
for entry, count in [("crowded", 3), ("spare_pairs", 1)]:
    for seed in range(512):
        cpu = model["CPU"](random.Random(seed))
        ix = cpu.get("ix")
        data = cpu.mem[200 : 200 + count * 2]
        lhs = int.from_bytes(cpu.mem[280:282], "little")
        rhs = int.from_bytes(cpu.mem[282:284], "little")
        cpu.run(program, entry=entry)
        assert cpu.mem[100] == data[0] | 22
        assert cpu.mem[102:104] == ((lhs + rhs) & 65535).to_bytes(2, "little")
        assert cpu.mem[104:106] == rhs.to_bytes(2, "little")
        assert cpu.mem[110 : 110 + count * 2] == data
        assert cpu.sp == 0xF002 and cpu.get("ix") == ix
