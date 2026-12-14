"""Check that the two input pairs and their sum survive a clobbering call."""

from pathlib import Path
import random
import runpy
import sys

model = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
program = model["Program"](Path(sys.argv[1]).read_text() + """
callee:
    ld hl, 0
    ld de, 0
    ld bc, 0
    ld iy, 0
    ret
""")
for seed in range(256):
    cpu = model["CPU"](random.Random(seed))
    lhs, rhs = cpu.get("hl"), cpu.get("de")
    cpu.run(program, entry="sink_sum")
    assert cpu.mem[100:102] == ((lhs + rhs) & 65535).to_bytes(2, "little")
    assert cpu.mem[102:104] == lhs.to_bytes(2, "little")
    assert cpu.mem[104:106] == rhs.to_bytes(2, "little")
    assert cpu.calls == 1 and cpu.sp == 0xF002
