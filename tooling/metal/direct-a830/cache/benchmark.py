#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Time real AIR and SPIR-V compilation through Engine with a mock BO transport."""
from pathlib import Path
import os
import statistics
import struct
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
out = here.parents[3] / "out/direct-a830"
arch = sys.argv[1] if len(sys.argv) > 1 else "arm64"
fixtures = out / arch / "src/piano-direct-a830"
work = out / ("benchmark-" + arch)
work.mkdir(exist_ok=True)
exe = work / "benchmark"
subprocess.run(["xcrun", "clang++", "-target", arch + "-apple-macos14.0", "-std=c++20", "-O3",
                here / "Benchmark.cpp", fixtures / "libpiano_a830_direct_mock.a", fixtures / "libpiano_a830_direct.dylib",
                "-Wl,-rpath," + str(fixtures), "-o", exe], check=True)

# Distinct conditional blocks and long dependent chains survive optimization.
for blocks in (256, 512):
    source = work / f"large-{blocks}.comp"
    with source.open("w") as f:
        print("""#version 450
layout(local_size_x = 64) in;
layout(set=0, binding=0, std430) buffer Data {float values[];};
void main() {
    uint i = gl_GlobalInvocationID.x;
    float x = values[i], y = values[i+1], z = values[i+2];""", file=f)
        for index in range(blocks):
            print(f"if (x > {index}.25) {{", file=f)
            print("x = fma(x, y, z);\n" * 40, file=f)
            print("}", file=f)
        print("values[i] = x; }", file=f)
    binary = source.with_suffix(".spv")
    subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.1", source, "-o", binary], check=True)
    subprocess.run(["spirv-val", binary], check=True)

times = {name: [] for name in ("cold", "disk", "memory")}
print("phase air_ns spirv_ns total_ns hits misses binary_bytes", flush=True)
for trial in range(5):
    with tempfile.TemporaryDirectory(dir=work) as directory:
        env = dict(os.environ, PIANO_DIRECT_SHADER_CACHE_DIR=directory, PIANO_DIRECT_SHADER_CACHE="1")
        sizes = set()
        expected = 0
        for phase in ("cold", "disk"):
            result = subprocess.check_output([exe, fixtures, work, phase], env=env, text=True)
            print(result, end="", flush=True)
            for line in result.splitlines():
                name, air, spv, total, hits, misses, size = line.split()
                if name == "cold":
                    expected = int(misses)
                counters = (0, expected) if name == "cold" else (expected, 0)
                if not expected or (int(hits), int(misses)) != counters:
                    raise RuntimeError("unexpected cache counters")
                times[name].append(int(total))
                sizes.add(int(size))
        if len(sizes) != 1:
            raise RuntimeError("warm binary size differs")
        if trial == 0:
            # Native file header (DirectShaderCacheFormat.hpp). A830 units hold 16 instructions.
            units = []
            for path in Path(directory).glob("*/*.ir3cache"):
                with path.open("rb") as entry:
                    units.append(struct.unpack_from("<I", entry.read(56), 52)[0])
            print("largest ir3 instruction units", sorted(units)[-2:], flush=True)
medians = {phase: statistics.median(values) for phase, values in times.items()}
print("median ns", medians)
for name in ("disk", "memory"):
    print(name, "speedup", medians["cold"] / medians[name])
