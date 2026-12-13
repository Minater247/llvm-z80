"""Place the useful increment after a long series of unrelated offsets."""
from pathlib import Path
import sys

for line in Path(sys.argv[1]).read_text().splitlines():
    if line.startswith('    %2:_(s8) = G_CONSTANT i8 1'):
        for i in range(1, 33):
            reg = 10 + 2 * i
            print(f'    %{reg}:_(s8) = G_CONSTANT i8 -{i}')
            print(f'    %{reg+1}:_(s8) = G_ADD %0, %{reg}')
            print(f'    G_STORE %{reg+1}(s8), %1(p0) :: (volatile store (s8) into %ir.port)')
    print(line)
