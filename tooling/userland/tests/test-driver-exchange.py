#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""W-563: an update never shows a mixture of two graphics drivers, and the next start has the whole new one.

The real install.sh on a scratch root. The kernel's view is a stand-in for `stat`: it stays with the folder it was mounted from, by inode,
as bindfs does, and the folder at its place has a number of its own (W-581). INSTALLER=FILE tests another install.sh (the one before W-563 fails here)."""
from concurrent.futures import ThreadPoolExecutor
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location('userland_test_fixtures', HERE / 'test-stage.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)
stage = fixtures.stage
INSTALLER = Path(os.environ.get('INSTALLER', HERE / 'install.sh'))
NGPU = '/private/var/ngpu'
STATE = '/private/var/db/piano-userland'
UNIT, NAME = 'gpu-nativeadrenometal6', 'NativeAdrenoMetal6'
OTHER = '/usr/local/libexec/piano-other'
WAITS = 'starts with the next restart'

STAT = r'''#!/bin/sh
case "$*" in
  *"/Cryptexes/App/System/Library/Frameworks") echo 2; exit ;;
  *"/Cryptexes/App/System/Library/Frameworks/NativeAdrenoMetal6.bundle") cat "$LAUNCHD/view" 2>/dev/null; exit ;;
esac
exec /usr/bin/stat "$@"
'''
# Before every command that changes files, and around the exchange: a copy of what a power cut there leaves.
CUTS = r'''
installer_pid=$$
cut_here() {
  [ -n "${CUTS:-}" ] || return 0
  cuts=$((${cuts:-0} + 1))
  /bin/mkdir "$CUTS/$cuts"
  for tree in ngpu ngpu.next ngpu.shown; do
    [ ! -d "$PIANO_USERLAND_ROOT/private/var/$tree" ] || /bin/cp -cRp "$PIANO_USERLAND_ROOT/private/var/$tree" "$CUTS/$cuts/"
    /usr/bin/stat -f "$tree %i" "$PIANO_USERLAND_ROOT/private/var/$tree/app-library/Frameworks" >> "$CUTS/$cuts/inodes" 2>/dev/null
  done
  if [ -e "$PIANO_USERLAND_ROOT/usr/local/libexec/piano-other" ]; then /bin/cp "$PIANO_USERLAND_ROOT/usr/local/libexec/piano-other" "$CUTS/$cuts/other"; fi
  if [ "${CUT_AT:-}" = "$cuts" ]; then kill -KILL "$installer_pid"; fi
}
mv() { cut_here; command mv "$@"; }
rm() { cut_here; command rm "$@"; }
cp() { cut_here; command cp "$@"; }
ln() { cut_here; command ln "$@"; }
install() { cut_here; command install "$@"; }
'''


def driver(version, *more, link=True):
    files = [('Contents/Info.plist', f'<plist>{version}</plist>\n'.encode()), ('Contents/Resources/gpu_bvh.metallib', f'bvh {version}'.encode())]
    files += [(f'Contents/MacOS/{name}', b'\xcf\xfa\xed\xfe' + f'{name} {version}'.encode() * 9)
              for name in ('NativeAdrenoMetal', 'libpiano_a830_compiler.dylib', 'libpiano_a830_direct.dylib')]
    rows = stage.gpu_app2_layer(UNIT, NAME, files + list(more))
    return rows if link else [row for row in rows if f'/{stage.GPU_OS_LINKS}/' not in row[0]['dest']]    # a release before W-581


def tree(folder):
    """{path: bytes or link target} of the driver in one copy of the folder; nothing of a copy that is not there."""
    return {p.relative_to(folder).as_posix(): os.readlink(p) if p.is_symlink() else p.read_bytes()
            for part in ('app-library/Frameworks', 'app-library/FrameworksInOS', 'addons') for p in (folder / part).rglob('*') if p.is_symlink() or p.is_file()}


def whole(rows):
    return {f['dest'].removeprefix(NGPU + '/'): data.decode() if f['kind'] == 'link' else data for f, data in rows}


class Tablet:
    def __init__(self, tmp, installer=INSTALLER):
        self.rig = fixtures.Rig(Path(tmp), '/bin/sh')
        fixtures.write(self.rig.tmp / 'bin/stat', STAT, 0o755)
        self.text = re.sub(r'^set -u$', lambda m: m.group() + CUTS, installer.read_text(), count=1, flags=re.M)
        self.folder = self.rig.root(NGPU)
        self.env = dict(self.rig.env)

    def stage(self, rows, other='1'):
        data = other.encode()
        first = ({'unit': 'piano-other', 'name': 'piano-other', 'owner': 'root:wheel', 'on': True, 'label': '-', 'kind': 'file',
                  'mode': '0755', 'sha256': fixtures.sha(data), 'dest': OTHER}, data)
        stage.sync_tree(self.rig.tmp / 'stage', stage.staging_tree({}, [first, *rows]))   # the driver's rows come last, as in a kit
        (self.rig.tmp / 'stage/install.sh').write_text(self.text)

    def start(self):
        """The kernel mounts the view from the folder that has the name now."""
        self.view = (self.folder / 'app-library/Frameworks').stat().st_ino
        bundle = self.folder / f'app-library/Frameworks/{NAME}.bundle'
        (self.rig.tmp / 'launchd/view').write_text(f'{bundle.stat().st_ino}\n' if bundle.exists() else '')

    def desktop(self):
        """The driver that everything in the running system finds."""
        for name in ('ngpu', 'ngpu.next', 'ngpu.shown'):
            folder = self.folder.with_name(name)
            if (folder / 'app-library/Frameworks').is_dir() and (folder / 'app-library/Frameworks').stat().st_ino == self.view:
                return tree(folder)
        return None

    def run(self, mode, **env):
        self.rig.env = {**self.env, **env}
        return self.rig.run(mode)

    def copies(self):
        return sorted(p.name for p in self.folder.parent.glob('ngpu?*'))

    def state(self, name):
        path = self.rig.root(f'{STATE}/{name}')
        return path.read_text().strip() if path.exists() else None


BOOT = subprocess.run(['/usr/sbin/sysctl', '-n', 'kern.bootsessionuuid'], capture_output=True, text=True).stdout.strip()


class DriverExchange(unittest.TestCase):
    maxDiff = 400

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='driver-exchange-')
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.old, self.new = driver('old', ('Contents/Resources/dropped.metallib', b'only the old one has it')), driver('new')
        self.tablet = self.installed(self.tmp / 'pad')

    def installed(self, tmp):
        tablet = Tablet(tmp)
        tablet.stage(self.old)
        code, out = tablet.run('--boot')
        self.assertEqual(code, 0, out)
        self.assertEqual(tree(tablet.folder), whole(self.old))
        self.assertEqual(tablet.copies(), [])
        tablet.start()
        return tablet

    def test_everything_keeps_the_old_driver_until_the_next_start(self):
        t = self.tablet
        debug = t.folder / 'debug/tu-debug'
        fixtures.write(debug, 'sysmem')
        t.stage(self.new, other='2')
        code, out = t.run('--live')
        self.assertEqual(code, 0, out)
        self.assertEqual(t.desktop(), whole(self.old))
        self.assertEqual(tree(t.folder), whole(self.new))
        self.assertIn(WAITS, out)
        self.assertEqual(t.state('startup-reboot-pending'), BOOT)       # live_ready: not an update without a restart
        self.assertIsNone(t.state('driver-restart'))                    # the updater restarts by itself
        self.assertEqual(debug.read_text(), 'sysmem')
        code, out = t.run('--check')
        self.assertEqual((code, WAITS in out), (0, True), out)
        t.start()
        self.assertEqual(t.desktop(), whole(self.new))
        code, out = t.run('--boot')
        self.assertEqual(code, 0, out)
        self.assertIn('changed:)', out)
        self.assertNotIn(WAITS, out)
        self.assertEqual(t.copies(), [])
        self.assertIsNone(t.state('driver-restart'))

    def test_a_start_without_a_change_copies_nothing(self):
        t = self.tablet
        before = t.folder.stat().st_ino
        cuts = self.tmp / 'cuts'
        cuts.mkdir()
        code, out = t.run('--boot', CUTS=str(cuts))
        self.assertEqual(code, 0, out)
        self.assertEqual(t.folder.stat().st_ino, before)
        self.assertFalse([p for p in cuts.iterdir() if (p / 'ngpu.next').exists()])

    def test_one_that_boot_completes_asks_for_one_more_start(self):
        t = self.tablet
        t.stage(self.new)
        code, out = t.run('--boot')
        self.assertEqual(code, 0, out)
        self.assertEqual(t.desktop(), whole(self.old))
        self.assertEqual(t.state('driver-restart'), BOOT)

    def test_two_updates_and_the_way_back_in_one_start(self):
        t = self.tablet
        for rows in (self.new, driver('third'), self.old):
            t.stage(rows)
            code, out = t.run('--live')
            self.assertEqual(code, 0, out)
            self.assertEqual(t.desktop(), whole(self.old))
            self.assertEqual(tree(t.folder), whole(rows))
            self.assertEqual(t.copies(), ['ngpu.shown'])
        t.start()
        self.assertEqual(t.run('--boot')[0], 0)
        self.assertEqual((t.desktop(), t.copies()), (whole(self.old), []))

    def test_the_link_into_the_os_cryptex_goes_with_the_driver(self):
        t = self.tablet
        for rows, shown in ((driver('old', link=False), self.old), (driver('old'), driver('old', link=False))):    # to a release before it, and back
            t.stage(rows)
            code, out = t.run('--live')
            self.assertEqual(code, 0, out)
            self.assertEqual(t.desktop(), whole(shown), 'the running system keeps the place it has')
            self.assertEqual(tree(t.folder), whole(rows))
            self.assertIn(WAITS, out)
            t.start()
            self.assertEqual((t.run('--boot')[0], t.desktop(), t.copies()), (0, whole(rows), []))

    def test_a_damaged_file_leaves_the_whole_old_driver(self):
        t = self.tablet
        t.stage(self.new, other='2')
        (t.rig.tmp / f'stage/files/{UNIT}/Contents/MacOS/libpiano_a830_direct.dylib').write_bytes(b'torn')
        code, out = t.run('--live')
        self.assertEqual(code, 1, out)
        self.assertEqual(t.desktop(), whole(self.old))
        self.assertEqual(tree(t.folder), whole(self.old))
        self.assertEqual(t.copies(), [])
        self.assertEqual(t.rig.root(OTHER).read_text(), '2')
        t.stage(self.new, other='2')
        self.assertEqual(t.run('--live')[0], 0)
        self.assertEqual(tree(t.folder), whole(self.new))

    def test_power_loss_at_any_point(self):
        t = self.tablet
        cuts = self.tmp / 'cuts'
        cuts.mkdir()
        t.stage(self.new, other='2')
        code, out = t.run('--live', CUTS=str(cuts))
        self.assertEqual(code, 0, out)
        steps = sorted((int(p.name) for p in cuts.iterdir()))
        self.assertGreater(len(steps), 25)
        mounted = []
        for step in steps:
            left = cuts / str(step)
            inodes = dict(line.split() for line in (left / 'inodes').read_text().splitlines())
            shown = [name for name, inode in inodes.items() if int(inode) == t.view]
            self.assertEqual(len(shown), 1, step)
            self.assertEqual(tree(left / shown[0]), whole(self.old), f'the running system at step {step}')
            at_start = tree(left / 'ngpu')
            self.assertIn(at_start, (whole(self.old), whole(self.new)), f'the next start after step {step}')
            mounted.append(at_start == whole(self.new))
            if (left / 'other').read_bytes() == b'2':
                self.assertTrue(mounted[-1], 'the driver comes before every other file')
        self.assertEqual(mounted, sorted(mounted))
        self.assertTrue(mounted[-1] and not mounted[0])

        def cut(step):
            """The power goes at STEP; the next start, its install.sh --boot, and the start after that."""
            pad = self.installed(self.tmp / f'pad-{step}')
            pad.stage(self.new, other='2')
            (self.tmp / f'cuts-{step}').mkdir()
            code, out = pad.run('--live', CUTS=str(self.tmp / f'cuts-{step}'), CUT_AT=str(step))
            self.assertEqual(code, -9, out)
            pad.start()
            first = pad.desktop()
            self.assertIn(first, (whole(self.old), whole(self.new)), step)
            code, out = pad.run('--boot')
            self.assertEqual(code, 0, out)
            self.assertEqual(pad.desktop(), first, step)
            self.assertEqual(tree(pad.folder), whole(self.new), step)
            self.assertEqual(pad.state('driver-restart'), BOOT if first == whole(self.old) else None, step)
            pad.start()
            code, out = pad.run('--boot')
            self.assertEqual((code, pad.desktop(), pad.copies()), (0, whole(self.new), []), out)
        with ThreadPoolExecutor(6) as pool:
            list(pool.map(cut, sorted({*steps[::4], *[s for s, new in zip(steps, mounted) if new][:3]})))


if __name__ == '__main__':
    unittest.main()
