#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CPU-only XR pixels. Run with nice -n 19 python3 tests/xr10.py."""
import argparse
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


def selectors(out):
    # Only the two methods under test. No Foundation, Metal runtime or IOKit.
    device = (direct / '../c179/direct/DirectDevice.inc').read_text()
    methods = [line for line in device.splitlines() if line.startswith(
        ('- (BOOL)supportsPublicXR10Formats ', '- (BOOL)supportsExtendedXR10Formats '))]
    source = '''#include <objc/runtime.h>
#include <assert.h>
__attribute__((objc_root_class)) @interface XRDevice { Class isa; }
@end
@implementation XRDevice
''' + '\n'.join(methods) + '''
@end
int main(void) {
    XRDevice *d = class_createInstance(objc_getClass("XRDevice"), 0);
    assert([d supportsPublicXR10Formats] && [d supportsExtendedXR10Formats]);
    object_dispose(d);
}
'''
    subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-x', 'objective-c',
                    '-', '-lobjc', '-o', out / 'selectors'], input=source, text=True, check=True)
    subprocess.run([out / 'selectors'], check=True)
    print('Public and extended XR selectors: YES')


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--composed', action='store_true',
                    help='also require the shared selector, export and ROP hunks')
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix='xr10-', dir=direct / 'tests') as tmp:
    out = Path(tmp)
    os.environ["TMPDIR"] = tmp
    if args.composed:
        selectors(out)
    (out / 'codec.inc').write_text(codec())
    (out / 'stock.inc').write_text(section('render/DirectRenderTests.cpp',
        'struct ExtendedDraw {', 'template <typename Program>'))
    (out / 'range.inc').write_text(section('../c179/direct/DirectCompanion.inc',
        'static uint8_t directExtendedRange(', '// The codec of a texture'))
    (out / 'blend.inc').write_text(section('render/DirectRenderEngine.cpp',
        'static void blend_in_shader(', 'RenderPipeline DirectRenderEngine::create_render_pipeline'))
    (out / 'clear.inc').write_text(section('../c179/direct/DirectCompanion.inc',
        '            if (codec->extended()) {', '            output.clearColor = clear;'))
    flags = ['-Wall', '-Wextra', '-Werror', '-ffp-contract=off', '-O0']
    (out / 'unbias.inc').write_text(section('gfx/DirectGraphicsXRNir.h',
        'static inline nir_def *\ngfx_xr_unbias', '// Shared with the host'))
    subprocess.run(['clang', '-std=c11', *flags, '-I', out, direct / 'tests/xr10_decode.c',
                    '-o', out / 'decode'], check=True)
    subprocess.run([out / 'decode'], check=True)
    subprocess.run(['clang', '-std=c11', *flags, '-c', kit / 'AdrenoPM4.c',
                    '-o', out / 'kit.o'], check=True)
    subprocess.run(['clang++', '-std=c++20', *flags, '-I', kit, '-I', out,
                    direct / 'tests/xr10.cpp', direct / 'tex/DirectTextureDescriptors.cpp',
                    direct / 'rop/DirectRopStatePm4.cpp', direct / 'present/DirectScanoutPlanner.cpp',
                    out / 'kit.o', '-o', out / 'pixels'], check=True)
    subprocess.run([out / 'pixels', *(['--composed'] if args.composed else [])], check=True)
