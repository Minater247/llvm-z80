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

for entry in ("operand_pairs", "index_pair", "any_pair"):
    cpu = model["CPU"](random.Random(0))
    data = cpu.mem[200:204]
    cpu.run(program, entry=entry)
    assert cpu.mem[100:106] == data[2:] + bytes([43, 0]) + data[:2]
    assert cpu.sp == 0xF002

for seed in range(512):
    cpu = model["CPU"](random.Random(seed))
    data = cpu.mem[200:212]
    lhs = int.from_bytes(data[6:8], "little")
    address = 0x1000 + seed
    cpu.mem[210:212] = ((address - lhs) & 65535).to_bytes(2, "little")
    result = (data[8] + cpu.mem[address]) & 255
    cpu.run(program, entry="fixed_copy")
    assert cpu.mem[100] == result
    assert cpu.mem[102:110] == data[:8]
    assert cpu.sp == 0xF002

    cpu = model["CPU"](random.Random(seed))
    data = cpu.mem[200:206]
    word = int.from_bytes(data[:2], "little")
    cpu.run(program, entry="live_pairs")
    assert cpu.mem[100:102] == data[2:4]
    assert cpu.mem[102:104] == ((word + 1) & 65535).to_bytes(2, "little")
    assert cpu.mem[104:106] == data[4:]
    assert cpu.sp == 0xF002
