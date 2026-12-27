#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay both frontends. Run the actual resource and presentation decisions with inert bridge and plane data."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
METAL = HERE.parents[2]
LINEAGE = METAL / 'nam-ssbo-range/source/build/c179-frontend-inputs'
PIANO = LINEAGE / 'piano/tooling/metal/turnip-a830'
CALLERS = ('WindowServer', 'RenamedRenderer', 'WeatherLike', 'PosterBoard', 'backboardd', 'AstroPoster')


def function(source, start):
    i = source.index(start)
    return source[i:source.index('\n}', i) + 2]


def replay(base, series, work):
    target = work / 'frontend.mm'
    env = dict(os.environ, LC_ALL='C')
    env.pop('NMB_FRAME_ROWS', None)
    subprocess.run([sys.executable, '-B', series / 'piano-frontend-patch.py',
                    base / 'NativeBridgeMetalFrontend.mm', target], check=True, env=env)
    patches = sorted(series.glob('*.patch'))
    for path in patches:
        with path.open('rb') as patch:
            subprocess.run(['/usr/bin/patch', '-s', '-f', '-F', '0', '-V', 'never', '-r', work / 'reject', target],
                           check=True, env=env, stdin=patch)
    print(base.name, len(patches), 'patches', flush=True)
    return target.read_text()


def test(base, series, work):
    source = replay(base, series, work)
    for stale in ('backMemorylessAsPrivate', 'reportMemoryless(', 'familyCapabilityForCaller', 'struct CallerImages',
                  'familyCaller(', 'callerImage(', 'FamilyCallerPolicy.h'):
        assert stale not in source, stale
    for required in ('if(asksMemoryless(_descriptor))return 0;', 'if(asksMemoryless(descriptor))return;',
                     'offset==UINT64_MAX && asksMemoryless(descriptor)?newDeviceTexture(descriptor):nmb_heap_new_texture',
                     'if(offset!=UINT64_MAX)return nil;', 'if(asksMemoryless(texture.descriptor))',
                     'if(!buffer || !xr10SurfaceRows(descriptor,surface,plane,offset,row))return nullptr;',
                     '[_resourceOwners removeAllObjects]', 'gAnswers[sel]=value && !xr10Withheld();',
                     'class_replaceMethod(cls,sel,(IMP)extendedXR10Answer'):
        assert required in source, required
    presenter = (PIANO / 'scanout/adapter/GpuScanoutPresenter.h').read_text()
    binding = function((PIANO / 'scanout/WindowServerScanout.h').read_text(), 'static void start(')
    assert binding.index('NBBindPresentationFormats(device') < binding.index('detachNewThread')
    parts = [function(presenter, 'constexpr MTLPixelFormat sourcePacking('),
             function(presenter, 'constexpr bool acceptsPacking(')]
    for name in ('bool asksMemoryless', 'NmbTexture *newDeviceTexture', 'uint64_t transientStore',
                 'void transientActions', 'bool b3a8Planes', 'bool xr10SurfaceRows', 'bool xr10Withheld'):
        parts.append(function(source, 'static ' + name + '('))
    size = function(source, '- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:')
    parts.append('static MTLSizeAndAlign heapSize(const NmbTextureDescriptor *d) {\n' + size.split('\n', 1)[1])
    i = source.index('static char gPresentationFormats;')
    parts.append(source[i:source.index('static BOOL extendedXR10Answer', i)])
    parts.append(function(source, 'static BOOL extendedXR10Answer('))
    if base.name == 'AdrenoMetal':
        assert 'child.target.transientSlots=_root.transientSlots;' in source
        assert '((NBRenderEncoder *)made).transientSlots=transientSlots;' in source
        assert 'attachment(d.depthAttachment,pass.depth,kDepthStore)' in source
        assert 'attachment(d.stencilAttachment,pass.stencil,kStencilStore)' in source
        store = function(source, '- (void)setStore:')
        parts.append('static uint64_t deferred(uint16_t _transientSlots, uint32_t slot, uint64_t value, bool options) {\n'
                     ' constexpr unsigned kStencilStore=9;\n' + store.split('\n', 1)[1].split(' ENCODE(')[0] +
                     ' return value;\n}\n#define TEST_DEFERRED 1')
    (work / 'methods.inc').write_text('\n'.join(parts))
    exe = work / 'probe'
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-fobjc-arc', '-Wall', '-Wextra', '-Werror',
                    '-I', work, '-I', base, '-I', PIANO, '-iquote', METAL.parents[1],
                    HERE / 'targets.mm', '-framework', 'Foundation', '-o', exe], check=True)
    for caller in CALLERS:
        link = work / caller
        os.link(exe, link)
        subprocess.run([link, caller], check=True)
    print(base.name, len(CALLERS), 'caller names passed', flush=True)


if __name__ == '__main__':
    for base, patches in ((METAL / 'c179/adapter', HERE.parent), (LINEAGE / 'AdrenoMetal', PIANO / 'frontend')):
        with tempfile.TemporaryDirectory() as directory:
            test(base, patches, Path(directory))
