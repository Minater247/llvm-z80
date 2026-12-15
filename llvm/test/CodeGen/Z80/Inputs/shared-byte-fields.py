"""Check that wrapping a shared shift preserves every observed bit."""

from pathlib import Path
import random
import runpy
import sys

z80 = runpy.run_path(str(Path(__file__).with_name("z80-execution.py")))
program = z80["Program"](Path(sys.argv[1]).read_text())
rng = random.Random(81)
for x in range(256):
    for y in (0, 255, rng.randrange(256)):
        swapped = (x >> 4) | (x << 4)
        for name, expected in (
            ("halves", (swapped & 85) | (y & 170)),
            ("blend", (x >> 5) | ((x << 3) & 24) | (y & 224)),
            ("interleaved", (swapped & 195) | (y & 60)),
            ("unmasked", (x >> 4) ^ ((x << 4) & 128)),
        ):
            cpu = z80["CPU"](rng)
            cpu.put("e", x)
            cpu.put("d", y)
            cpu.run(program, entry=name)
            assert cpu.get("a") == expected, (name, x, y, cpu.get("a"), expected)
