"""Check word additions with a constant, a load and a live source."""

import random
import runpy
import sys
from pathlib import Path

model = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
program = model["Program"](Path(sys.argv[1]).read_text())
for entry in ("offset", "read_sum", "reuse", "count", "difference"):
    for seed in range(256):
        cpu = model["CPU"](random.Random(seed))
        x = cpu.get("de")
        y = int.from_bytes(cpu.mem[200:202], "little")
        if entry == "count":
            cpu.put("de", (-3 * y) & 65535)
        cpu.run(program, entry=entry)
        if entry == "count":
            assert cpu.get("hl") == 0
        elif entry == "difference":
            extra = int.from_bytes(cpu.mem[204:206], "little")
            assert cpu.get("hl") == (1024 - x - y - extra) & 65535
        elif entry == "reuse":
            assert cpu.get("hl") == y
            assert cpu.mem[202:204] == ((x + y) & 65535).to_bytes(2, "little")
        else:
            assert cpu.get("hl") == (x + (200 if entry == "offset" else y)) & 65535
        assert cpu.sp == 0xF002
