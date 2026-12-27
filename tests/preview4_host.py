#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the Direct lookup path against memory-only objects. No Metal device or bundle."""
from preview4_record import decode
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
    transport = ENGINE / 'render/DirectRenderTransport.cpp'
    emit('period.inc', section(transport.with_suffix('.hpp'), 'static constexpr auto sample_period',
                               'static constexpr uint64_t batch_bytes'))
    emit('expire.inc', section(transport, 'const auto cutoff = now - TransientCredit::sample_period;',
                               'if (idle_pool_timer'))
    emit('take.inc', section(transport, 'const uint64_t needed_mapped = rounded;', 'auto bo = take_cached();'))
    env = dict(os.environ, TMPDIR=str(tmp))
    subprocess.run(['clang++', '-std=c++20', '-fobjc-arc', '-framework', 'Foundation',
                    '-I', tmp, '-I', ENGINE, '-Wall', '-Werror', '-O0',
                    Path(__file__).with_suffix('.mm'), '-o', tmp / 'host'], env=env, check=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=ROOT) as work:
        build(Path(work))
        host = subprocess.run([Path(work) / 'host'], capture_output=True, text=True)
        print(host.stderr, end='')
        host.check_returncode()
        lines = host.stdout.splitlines()
        print(lines.pop())
        trace = ['pfr 1', 'tex 4 2 10 16 16 1 1 1 1 1 0 1', 'render 7 2 16 16',
                 'e7 draw 3 0 3 1', 'e7 end', *lines]
        row, = decode(trace + [f'eof {len(trace) + 1}'])
        assert [h['state'] for h in row['handles']] == ['reachable', 'unread', 'empty', 'unread']
        assert row['sampled'] == 'unknown' and row['coverage'] == 'unknown'
        print('recorder round trip passed')
