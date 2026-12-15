"""Check the source byte and carry direction for all byte shift counts."""

from pathlib import Path
import random
import runpy
import sys

z80 = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
program = z80["Program"](Path(sys.argv[1]).read_text())
cpu = z80["CPU"](random.Random(207))
initial = cpu.r.copy()
alternate = cpu.alt.copy()


def check(name, x, y, n, expected):
    cpu.r, cpu.alt = initial.copy(), alternate.copy()
    cpu.sp = 0xf000
    cpu.put("e", x)
    cpu.put("d", y)
    cpu.put("c", n)
    cpu.run(program, entry=name)
    assert cpu.get("a") == expected & 255, (name, x, y, n, cpu.get("a"), expected)
    assert cpu.sp == 0xf002
    assert cpu.get("ix") == initial["ixh"] * 256 + initial["ixl"]


for x in range(256):
    y = x ^ 0xa5
    word = x << 8 | y
    check("short_left", x, y, 0, word >> 2)
    check("short_right", x, y, 0, word >> 1)
    check("zero", x, y, 0, y)
    for k in range(8):
        n = (x & 248) | k
        check("left", x, y, n, word >> (8 - k))
        check("right", x, y, n, word >> k)
        check("compact", x, n, 0, (x << k) | (x >> (8 - k)))
        check("fast", x, n, 0, (x >> k) | (x << (8 - k)))

for n in range(8):
    check("edge", n, 0, 0, 128 >> n)
    check("even", n, 0, 0, 6 << n)
    check("positive", n, 0, 0, 22 >> n)
    check("negative", n, 0, 0, -10 >> n)
    check("odd", n, 0, 0, 5 << n)
    check("sign", n, 0, 0, -80 >> n)
