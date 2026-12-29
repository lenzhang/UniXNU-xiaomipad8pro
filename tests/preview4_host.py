#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the Direct lookup path against memory-only objects. No Metal device or bundle."""
from preview4_record import decode
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def section(path, start, end):
    text = path.read_text()
    i = text.index(start)
    return text[i:text.index(end, i)]


def idr(y):
    """Generate a 16x16 baseline H.264 access unit from scratch."""
    def ue(value):
        bits = f'{value + 1:b}'
        return '0' * (len(bits) - 1) + bits

    def pack(bits):
        bits += '0' * (-len(bits) % 8)
        return int(bits, 2).to_bytes(len(bits) // 8, 'big')

    def nal(kind, data):
        return bytes([0, 0, 0, 1, kind]) + data

    sps = bytes([66, 0, 10]) + pack(ue(0) * 2 + ue(2) + ue(1) + '0' + ue(0) * 2 + '11001')
    pps = pack(ue(0) * 2 + '00' + ue(0) * 3 + '000' + ue(0) * 3 + '0001')
    header = pack(ue(0) + ue(2) + ue(0) + '0000' + ue(0) + '00' + ue(0) + ue(25))
    pcm = bytes([y]) * 256 + bytes([128]) * 128
    data = nal(0x67, sps) + nal(0x68, pps) + nal(0x65, header + pcm + bytes([128]))
    return struct.pack('=i', len(data)) + data


def build(tmp):
    # This historical source-level probe is separate from prebuilt pack verification.
    if not os.getenv('DIRECTMETAL_TEST_FIXTURES'):
        raise SystemExit('Set DIRECTMETAL_TEST_FIXTURES to the archived c179 and direct-a830 fixture directory')
    metal = Path(os.environ['DIRECTMETAL_TEST_FIXTURES'])
    direct = metal / 'c179/direct'
    engine = metal / 'direct-a830'

    def emit(name, *parts):
        (tmp / name).write_text('\n'.join(parts))

    def part(file, start, end):
        return section(direct / f'Direct{file}.inc', start, end)

    emit('ranges.inc', part('Metal', 'struct DirectRange {', 'struct DirectAccess {'),
         part('Stats', 'struct DirectReachStats {', 'struct DirectStatsQueue {'))
    emit('index.inc', part('Arguments', 'class DirectArgumentTextures {', 'static MTLResourceID'),
         part('Residency', 'class DirectReach {', '@implementation'))
    emit('lookup.inc', part('Reflection', 'struct DirectArgumentHandles {', 'static NAMDirectComputeReflection*'),
         part('Commands', 'struct DirectBoundArguments {', 'struct DirectKernelLookups {'),
         part('Arguments', 'static bool directSiblingFound', 'static void directCountKernelLookups'))
    transport = engine / 'render/DirectRenderTransport.cpp'
    emit('period.inc', section(transport.with_suffix('.hpp'), 'static constexpr auto sample_period',
                               'static constexpr uint64_t batch_bytes'))
    emit('expire.inc', section(transport, 'const auto cutoff = now - TransientCredit::sample_period;',
                               'if (idle_pool_timer'))
    emit('take.inc', section(transport, 'const uint64_t needed_mapped = rounded;', 'auto bo = take_cached();'))
    env = dict(os.environ, TMPDIR=str(tmp))
    ffmpeg = Path('/opt/homebrew/opt/ffmpeg')
    subprocess.run(['clang++', '-std=c++20', '-fobjc-arc', '-framework', 'Foundation',
                    '-I', tmp, '-I', engine, '-I', ffmpeg / 'include',
                    '-L', ffmpeg / 'lib', '-lavcodec', '-lavutil', '-Wall', '-Werror', '-O0',
                    Path(__file__).with_suffix('.mm'), '-o', tmp / 'host'], env=env, check=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=ROOT) as work:
        build(Path(work))
        host = subprocess.run([Path(work) / 'host'], input=idr(48) + idr(192), capture_output=True)
        print(host.stderr.decode(), end='')
        host.check_returncode()
        lines = host.stdout.decode().splitlines()
        print(lines.pop())
        trace = ['pfr 1', 'tex 4 2 10 16 16 1 1 1 1 1 0 1', 'render 7 2 16 16',
                 'e7 draw 3 0 3 1', 'e7 end', *lines]
        row, = decode(trace + [f'eof {len(trace) + 1}'])
        assert [h['state'] for h in row['handles']] == ['reachable', 'unread', 'empty', 'unread']
        assert row['sampled'] == 'unknown' and row['coverage'] == 'unknown'
        print('recorder round trip passed')
