# SPDX-License-Identifier: MIT
"""Hold the mesh route's tessellator against Microsoft's published one, on the CPU.

python3 check-tessellator.py AIRCONV MESA OUT: the patched airconv source and a Mesa source tree, whose
src/gallium/auxiliary/tessellator is Microsoft's code (MIT). Prints each kind of difference, how often and the first one.
It fails today: see tessellator/README.md."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import subprocess
import sys

airconv, mesa, out = (Path(p).resolve() for p in sys.argv[1:4])
out.mkdir(parents=True, exist_ok=True)
here = Path(__file__).resolve().parent / 'tessellator'
theirs = mesa / 'src/gallium/auxiliary/tessellator'
cxx = [os.environ.get('HOST_CXX', 'clang++'), '-std=c++20', '-O2']
checked = cxx + ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined']
jobs = {
    'ours': checked + ['-w', f'-DAIR_TESSELLATION="{airconv / "shaders/air_tessellation.metal"}"', '-I', here, '-c', here / 'ours.cpp'],
    # its own code reads a field before it is set, so without the sanitizer
    'microsofts': cxx + ['-w', '-DHAVE_PTHREAD', '-I', theirs, '-I', mesa / 'src', '-I', mesa / 'include', '-c', theirs / 'tessellator.cpp'],
    'test': checked + ['-Wall', '-Wextra', '-I', here, '-I', theirs, '-c', here / 'tessellator_test.cpp'],
}
with ThreadPoolExecutor(3) as pool:
    list(pool.map(lambda j: subprocess.run(j[1] + ['-o', out / f'{j[0]}.o'], check=True), jobs.items()))
subprocess.run(checked + [out / f'{name}.o' for name in jobs] + ['-o', out / 'tessellator'], check=True)
with ThreadPoolExecutor(4) as pool:  # a domain and a partitioning each
    parts = list(pool.map(lambda n: subprocess.run([out / 'tessellator', str(n)], timeout=120, capture_output=True, text=True), range(8)))
for part in parts:
    print(part.stdout + part.stderr, end='')
sys.exit(any(part.returncode for part in parts))
