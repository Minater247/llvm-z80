"""Check every defined shift count for a three-byte value on the Z80."""

from pathlib import Path
import random
import runpy
import sys

z80 = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
program = z80["Program"](Path(sys.argv[1]).read_text())
rng = random.Random(73)
for x in (0, 1, 0xffffff, 0x800000, 0x123456, 0x89abcd):
    signed = x if x < 0x800000 else x - 0x1000000
    for n in range(24):
        for op, expected in (("shl", x << n), ("lshr", x >> n), ("ashr", signed >> n)):
            cpu = z80["CPU"](rng)
            cpu.put("de", x & 65535)
            cpu.put("c", x >> 16)
            cpu.put("l", n)
            cpu.run(program, entry=op)
            value = cpu.get("hl") | (cpu.get("e") << 16)
            assert value == expected & 0xffffff, (op, x, n, value, expected)
