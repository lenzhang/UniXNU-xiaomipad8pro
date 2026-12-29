#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host only. Pass the pristine pinned DarwinBootPkg/Driver directory.
For the old path, pass an export of the earlier firmware/patches as argument two.
"""
import itertools
import json
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess
import sys
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
LOCAL_BARS = '0ee61e88c88d2d99decca9da04de58f524f3fe61'
PUBLIC_BARS = 'd2da9e338944b78c91114a41287fa61407efdc9d'
BARS = (LOCAL_BARS if subprocess.run(['git', '-C', str(ROOT), 'merge-base', '--is-ancestor', LOCAL_BARS, 'HEAD'],
                                     env=GIT_ENV, stderr=subprocess.DEVNULL).returncode == 0
        else PUBLIC_BARS)
CURRENT = ROOT / 'firmware/patches'
DRIVER = Path('DarwinBootPkg/Driver')
MU = Path('Silicon/Silicium/SiliciumPkg')
BM = MU / 'Library/BootManagerLib'


def export(tmp, base, patches):
    driver = tmp / DRIVER
    driver.mkdir(parents=True)
    for name in ('DarwinBoot.c', 'Entry.S', 'WindowSize.h', 'BootArgs.h'):
        shutil.copyfile(base / name, driver / name)
    # Stage only the sources needed here. Never apply against the enclosing checkout.
    env = dict({k: v for k, v in os.environ.items() if not k.startswith('GIT_')}, GIT_CEILING_DIRECTORIES=str(tmp.parent))
    for series, tree, paths in [
        (patches, 'darwinboot', [str(DRIVER / f) for f in ('DarwinBoot.c', 'Entry.S', 'WindowSize.h')]),
        (patches, 'mu-silicium', [str(MU / 'Include/PianoBoot/*.h'), str(BM / 'EarlyBootPicture.h')]),
        # Keep identical assertions on both sides of a regression run.
        (CURRENT, 'darwinboot', ['Test/boot-logo.c', 'Test/boot-picture.c']),
        (CURRENT, 'mu-silicium', [str(BM / 'Test/early-boot-picture.c')]),
    ]:
        for patch in sorted((series / tree).glob('[0-9][0-9][0-9][0-9]-*.patch')):
            subprocess.run(['git', 'apply', *['--include=' + p for p in paths], patch],
                           cwd=tmp, env=env, check=True)
    # Overlay the test-only UEFI declarations for the actual headers' platform includes.
    for header in [tmp / BM / 'EarlyBootPicture.h', tmp / MU / 'Include/PianoBoot/BootVideo.h',
                   driver / 'BootArgs.h']:
        for name in re.findall(r'^#include <([^>]+)>', header.read_text(), re.M):
            if not name.startswith('PianoBoot/'):
                (tmp / name).parent.mkdir(parents=True, exist_ok=True)
                (tmp / name).write_text('#ifndef NULL\n#define NULL ((void *)0)\n#endif\n')
    # Only used by the old diagnostic painter on a failed legacy allocation.
    (tmp / 'DiagFont.h').write_text('#define GLYPH_FONT {[126 - 32] = 0}\n')
    # The DarwinBoot shim in 0010 forwards directly to the Mu GOP decoder.
    patch = next((patches / 'darwinboot').glob('0010-*.patch')).read_text()
    shim = patch.split('@@', 2)[2].split('diff --git', 1)[0]
    video = ''.join(line[1:] for line in shim.splitlines(True) if line.startswith('+'))
    (tmp / 'video.inc').write_text(video)


def caller(tmp):
    # Link unchanged regions of Boot, including the whole interval between the
    # final memory clean and the branch. No ARM, MMIO or watchdog code is run.
    source = (tmp / DRIVER / 'DarwinBoot.c').read_text()
    boot = source[source.index('\nBoot ('):]

    def region(start, end, text=source):
        i = text.index(start)
        return text[i:text.index(end, i)]

    helpers = (region('VOID EFIAPI DarwinEnter (', '#define READ_SYSREG')
               + region('STATIC\nEFI_STATUS\nReadBootVideo', 'STATIC\nEFI_STATUS\nReadFile')
               + region('STATIC CONST struct {\n  VENDOR_DEVICE_PATH', 'STATIC\nEFI_STATUS\nParseKernelHeader')
               + region('STATIC\nUINT64\nRunEnd', 'STATIC\nUINTN\nMemoryPlanMap'))
    (tmp / 'loader.inc').write_text(helpers)
    present = (region('  UINT64                          Video[6];', '  (VOID)This;', boot)
               + region('  Status = ReadBootVideo (Video);', '  Status = ReadFile (Root, Request->KernelPath', boot)
               + region('  CopyMem (Args->Video,', '\n', boot) + '\n')
    (tmp / 'present.inc').write_text(present)
    anchor = 'CleanRuns[Index].size);\n        }\n      }\n'
    (tmp / 'enter.inc').write_text(region(anchor, '      CpuDeadLoop ();', boot)[len(anchor):])
    asm = (tmp / DRIVER / 'Entry.S').read_text()
    assert all('ASM_FUNC(' + name + ')' in asm for name in ('DarwinEnter', 'DarwinEnterExtra'))
    assert not re.search(r'^\s*st\w+\s', asm, re.M), 'store in EL1 tail'


def scored_frames(values, scorer):
    frames = []
    for i in range(2):
        x, y, w, h, tx, ty, tw, fill, shade = values[9*i:9*i+9]
        row = dict(start=i, scene='logo', logo=[x, y, w, h])
        if shade:
            row.update(scene='bar', track=[tx, ty, tw, 1], luma=shade, fill=fill)
        frames.append(row)
    # A synthetic frame pair has no camera clock or desktop. Keep its evidence OPEN.
    leg = dict(last_frame=1, sessions=[dict(boot='synthetic', frames=frames)])
    result = json.loads(subprocess.check_output([sys.executable, '-B', scorer],
                                               input=json.dumps(dict(legs=[leg])), text=True))
    assert result['observation'] == 'OPEN'
    return result['legs'][0]['sessions'][0]


def run(tmp):
    scorer = tmp / 'score.py'
    for name in ('score.py', 'frames.py', 'timeline.py'):
        (tmp / name).write_bytes(subprocess.check_output(
            ['git', 'show', f'{BARS}:tooling/display/boot-bars/{name}'], cwd=ROOT, env=GIT_ENV))
    cc = ['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-I', tmp / MU / 'Include']
    errors = []
    for name in ('boot-picture', 'boot-logo'):
        subprocess.run([*cc, tmp / 'Test' / (name + '.c'), '-o', tmp / name], check=True)
        if subprocess.run([tmp / name]).returncode:
            errors.append(name)
    exe = tmp / 'handoff'
    subprocess.run([*cc, '-fshort-wchar', '-I', tmp, '-I', tmp / DRIVER, '-I', tmp / BM,
                    HERE / 'handoff.c', '-o', exe], check=True)
    if subprocess.run([exe]).returncode:
        errors.append('early ESP fixture')
    printed, painted = map(int, subprocess.check_output([exe, 'legacy']).split())
    if printed:
        errors.append('legacy success printed to console')
    if painted:
        errors.append('legacy failure painted to GOP')
    for flags in itertools.product(range(2), repeat=4):
        logo, padded, extra, meter = flags
        data = list(map(int, subprocess.check_output([exe, *map(str, flags)]).split()))
        padding, live, flushes = data[:3]
        first, tail, equal, total = data[-4:]
        result = scored_frames(data[3:-4], scorer)
        a, b = result['spans']
        expected = 'bar' if meter else 'logo'
        checks = {'padding': padding and tail, 'row zero': first, 'whole frame': equal,
                  'flush': flushes == total == 1, 'logo released': live == 0,
                  'scorer': a['scene'] == b['scene'] == expected and a['logo'] == b['logo']
                  and a.get('fill') == b.get('fill') and a.get('luma') == b.get('luma')
                  and len(result['appearances']) == meter and result['counts']['growing'] == 0}
        bad = [name for name, ok in checks.items() if not ok]
        if bad:
            errors.append(f'logo={logo} pad={padded} extra={extra} meter={meter}: {", ".join(bad)}')
    if errors:
        sys.exit('\n'.join(errors))
    print('legacy console quiet, 16 guarded handoffs passed, 8 logo and 8 fixed meter pairs (OPEN)')


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    patches = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else CURRENT
    with tempfile.TemporaryDirectory(dir=ROOT) as directory:
        tmp = Path(directory)
        export(tmp, Path(sys.argv[1]), patches)
        caller(tmp)
        run(tmp)
