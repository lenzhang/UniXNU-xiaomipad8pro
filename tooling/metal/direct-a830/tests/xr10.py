#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only XR pixels. Run with nice -n 19 python3 tests/xr10.py."""
import os
from pathlib import Path
import subprocess
import tempfile

direct = Path(__file__).resolve().parents[1]
kit = direct.parents[2] / 'package/PianoA830/kits/AdrenoPM4'


def section(path, begin, end):
    text = (direct / path).read_text()
    start = text.index(begin)
    return text[start:text.index(end, start)]


def codec():
    # Compile the same arithmetic as the 2D and volume fragments. Use a host
    # overload for the Metal vector constructor.
    path = 'kernels/video_codec.metal'
    code = (section(path, 'static float3 srgb_to_linear', 'static float ten_in_16') +
            section(path, 'static float4 extended_decoded', '// One plane of a 3D'))
    return code.replace('constant ', 'const ').replace('float4(', 'make_float4(')


with tempfile.TemporaryDirectory(prefix='xr10-', dir=direct / 'tests') as tmp:
    out = Path(tmp)
    os.environ["TMPDIR"] = tmp
    (out / 'codec.inc').write_text(codec())
    (out / 'stock.inc').write_text(section('render/DirectRenderTests.cpp',
        'struct ExtendedDraw {', 'template <typename Program>'))
    (out / 'range.inc').write_text(section('../c179/direct/DirectCompanion.inc',
        'static uint8_t directExtendedRange(', '// The codec of a texture'))
    flags = ['-Wall', '-Wextra', '-Werror', '-ffp-contract=off', '-O0']
    subprocess.run(['clang', '-std=c11', *flags, '-c', kit / 'AdrenoPM4.c',
                    '-o', out / 'kit.o'], check=True)
    subprocess.run(['clang++', '-std=c++20', *flags, '-I', kit, '-I', out,
                    direct / 'tests/xr10.cpp', direct / 'tex/DirectTextureDescriptors.cpp',
                    direct / 'rop/DirectRopStatePm4.cpp', direct / 'present/DirectScanoutPlanner.cpp',
                    out / 'kit.o', '-o', out / 'pixels'], check=True)
    subprocess.run([out / 'pixels'], check=True)
