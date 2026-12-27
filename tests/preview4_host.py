#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the Direct lookup path against memory-only objects. No Metal device or bundle."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
METAL = ROOT / 'tooling/metal'
DIRECT = METAL / 'c179/direct'
ENGINE = METAL / 'direct-a830'


def section(path, start, end):
    text = path.read_text()
    i = text.index(start)
    return text[i:text.index(end, i)]


def build(tmp):
    def emit(name, *parts):
        (tmp / name).write_text('\n'.join(parts))

    def part(file, start, end):
        return section(DIRECT / f'Direct{file}.inc', start, end)

    emit('ranges.inc', part('Metal', 'struct DirectRange {', 'struct DirectAccess {'),
         part('Stats', 'struct DirectReachStats {', 'struct DirectStatsQueue {'))
    emit('index.inc', part('Arguments', 'class DirectArgumentTextures {', 'static MTLResourceID'),
         part('Residency', 'class DirectReach {', '@implementation'))
    emit('lookup.inc', part('Reflection', 'struct DirectArgumentHandles {', 'static NAMDirectComputeReflection*'),
         part('Commands', 'struct DirectBoundArguments {', 'struct DirectKernelLookups {'),
         part('Arguments', 'static bool directSiblingFound', 'static void directCountKernelLookups'))
    env = dict(os.environ, TMPDIR=str(tmp))
    subprocess.run(['clang++', '-std=c++20', '-fobjc-arc', '-framework', 'Foundation',
                    '-I', tmp, '-I', ENGINE, '-Wall', '-Werror', '-O1',
                    Path(__file__).with_suffix('.mm'), '-o', tmp / 'host'], env=env, check=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=ROOT) as work:
        build(Path(work))
        subprocess.run([Path(work) / 'host'], check=True)
