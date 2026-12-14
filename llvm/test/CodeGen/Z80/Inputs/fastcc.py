"""Execute local calls with randomized primary and alternate registers."""
import importlib.util
from pathlib import Path
import random
import subprocess
import sys

directory = Path(__file__).parent
spec = importlib.util.spec_from_file_location("execution", directory / "z80-execution.py")
execution = importlib.util.module_from_spec(spec)
spec.loader.exec_module(execution)


def compile_ir(name, *options):
    source = directory.parent / ("fastcc-" + name + ".ll")
    assembly = subprocess.check_output(
        [sys.argv[1], "-verify-machineinstrs", *options, source, "-o", "-"],
        text=True,
    )
    return execution.Program(
        assembly.replace("(cursor)", "(8192)")
        .replace("(last)", "(8196)")
        .replace("(result)", "(8200)")
        .replace("(out)", "(8201)")
    )


rng = random.Random(80)
for allocator in ("-regalloc=z80", "-regalloc=greedy"):
    layout = compile_ir("layout", allocator)
    output = compile_ir("output", allocator)
    results = compile_ir("results", allocator, "-mattr=+alternate-regs")
    for byte in range(256):
        cpu = execution.CPU(rng)
        address = 0x31FF + byte
        cpu.put("de", address)
        cpu.put("c", byte)
        cpu.run(layout, entry="test")
        assert cpu.mem[8201] == byte
        assert cpu.read(f"({address})", 2) == address + 1
        assert cpu.mem[address + 3] == byte ^ 42

        cpu = execution.CPU(rng)
        word = rng.randrange(65536)
        cpu.put("de", word)
        cpu.put("c", byte)
        cpu.run(output, entry="run")
        assert cpu.get("hl") == word
        assert cpu.mem[8200] == byte

        cpu = execution.CPU(rng)
        cpu.put("de", word)
        cpu.run(output, entry="fields")
        assert cpu.get("hl") == (word + 3) & 65535
        assert cpu.mem[8200] == 3

        cpu = execution.CPU(rng)
        cpu.put("e", byte)
        cpu.write("(8192)", address, 2)
        expected = byte
        for value in cpu.mem[address : address + 4]:
            expected ^= value
        cpu.run(results, entry="run")
        assert cpu.mem[8200] == expected
        assert cpu.read("(8192)", 2) == address + 4
        assert cpu.read("(8196)", 2) == address + 4
