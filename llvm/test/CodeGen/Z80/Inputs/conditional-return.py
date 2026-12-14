"""Check both paths through a conditional return and the stack on exit."""

import random
import runpy
import sys
from pathlib import Path

model = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
program = model["Program"](Path(sys.argv[1]).read_text())
for value in range(256):
    cpu = model["CPU"](random.Random(value))
    cpu.put("e", value)
    cpu.run(program, entry="maybe_store")
    assert cpu.sp == 0xF002
    if value:
        assert cpu.writes == {512} and cpu.mem[512] == 9
        assert cpu.cycles == taken + 24
    else:
        assert not cpu.writes
        taken = cpu.cycles
