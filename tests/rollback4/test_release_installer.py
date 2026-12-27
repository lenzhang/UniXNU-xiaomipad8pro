#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""tablet/install-release.sh on a scratch root: the owner's launchctl choices, their own files, a cut at every rename, runtime rows."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from support import RELEASE_INSTALLER, STATE, TOOL, ScratchTest, fixtures, job, stage, tool  # noqa: E402

JOB = 'com.test.helper'
# mv, then a kill of the installer after the rename whose number is $CUT_AT.
CUT_MV = r'''#!/bin/sh
/bin/mv "$@" || exit $?
[ -n "${CUT_AT:-}" ] || exit 0
n=$(($(cat "$LAUNCHD/renames" 2>/dev/null || echo 0) + 1)); echo "$n" > "$LAUNCHD/renames"
[ "$n" != "$CUT_AT" ] || kill -KILL "$PPID"
'''


class ReleaseInstaller(ScratchTest):
    def live(self, rig, units=None, mode='--live'):
        if units is not None:
            rig.files(units)
        return rig.run(mode, RELEASE_INSTALLER)

    def test_a_job_the_owner_enabled_is_loaded_though_the_manifest_has_it_off(self):
        rig = self.rig()
        (rig.tmp / 'launchd/enabled').write_text(f'system/{JOB}\n')
        code, output = self.live(rig, [job(JOB, False)])
        self.assertEqual(code, 0, output)
        self.assertIn(f'system/{JOB}', rig.loaded())
        self.assertEqual(self.live(rig, mode='--check')[0], 0)
        code, output = self.live(rig, [job(JOB, False, note='changed')])
        self.assertEqual(code, 0, output)
        self.assertIn(f'system/{JOB}', rig.loaded())

    def test_opt_outs_stay(self):
        rig = self.rig()
        code, output = self.live(rig, [job(JOB, False)])
        self.assertEqual((code, rig.loaded()), (0, set()), output)
        (rig.tmp / 'launchd/disabled').write_text(f'system/{JOB}\n')
        code, output = self.live(rig, [job(JOB, True)])
        self.assertEqual((code, rig.loaded()), (0, set()), output)
        self.assertIn('turned off by the owner', output)
        self.assertEqual((rig.tmp / 'launchd/disabled').read_text(), f'system/{JOB}\n')
        self.assertFalse([c for c in rig.calls if c.split()[0] in ('enable', 'disable')])

    def test_the_file_the_owner_put_in_later_is_the_one_that_comes_back(self):
        rig = self.rig()
        dest = fixtures.write(rig.root(TOOL), 'first')
        self.assertEqual(self.live(rig, [tool(b'release')])[0], 0)
        dest.write_text('second')
        code, output = self.live(rig, [])
        self.assertEqual((code, dest.read_text()), (0, 'second'), output)
        self.assertEqual(self.live(rig, [tool(b'release')])[0], 0)
        self.assertEqual(dest.read_bytes(), b'release')
        code, output = self.live(rig, [])
        self.assertEqual((code, dest.read_text()), (0, 'second'), output)
        first = rig.root(f'{STATE}/prev{TOOL}.{fixtures.sha(b"first")}')
        self.assertEqual(first.read_text(), 'first', 'the older original is still there')

    def test_a_half_written_row_does_not_block_the_next_run(self):
        rig = self.rig()
        tree = rig.files([tool(b'release'), tool(b'other', 'second', '/usr/local/bin/second')])
        rows = tree['manifest.tsv'][0].splitlines(keepends=True)[1:]
        fixtures.write(rig.root(STATE + '/pending.tsv'), rows[0] + rows[1][:len(rows[1]) // 2])
        fixtures.write(rig.root(TOOL), 'release', 0o755)
        code, output = self.live(rig)
        self.assertEqual(code, 0, output)
        self.assertIn('its last row was cut', output)
        code, output = self.live(rig, [])
        self.assertEqual(code, 0, output)
        self.assertFalse(rig.root(TOOL).exists(), 'the row written before the cut kept its ownership')

    def sealed(self, version):
        base = '/Applications/PianoTabletSettings.app/Contents/'
        return ('settings', True, [(base + 'Info.plist', '0644', b'info ' + version), (base + 'MacOS/PianoTabletSettings', '0755', b'code ' + version),
                                   (base + '_CodeSignature/CodeResources', '0644', b'seal ' + version)])

    def contents(self, rig):
        root = rig.root('/Applications/PianoTabletSettings.app')
        return {p.relative_to(root).as_posix(): p.read_bytes() for p in root.rglob('*') if p.is_file()}

    def test_a_reseal_cut_at_any_rename_ends_whole(self):
        old, new = [self.sealed(b'1')], [self.sealed(b'2')]
        cuts = 0
        for cut in range(1, 40):
            rig = self.rig(f'cut{cut}')
            fixtures.write(rig.tmp / 'bin/mv', CUT_MV, 0o755)
            self.assertEqual(self.live(rig, old)[0], 0)
            whole_old = self.contents(rig)
            rig.env['CUT_AT'] = str(cut)
            code, _ = self.live(rig, new)
            rig.env['CUT_AT'] = ''
            if code == 0:
                break
            cuts += 1
            back = cut % 2 == 0   # forward again, or back to the old set
            code, output = self.live(rig, old if back else new)
            self.assertEqual(code, 0, output)
            got = self.contents(rig)
            self.assertEqual({v.rsplit(b' ', 1)[1] for v in got.values()}, {b'1' if back else b'2'}, f'cut {cut}')
            self.assertEqual(got.keys(), whole_old.keys())
            self.assertEqual(self.live(rig, mode='--check')[0], 0)
            code, output = self.live(rig, [])
            self.assertEqual((code, self.contents(rig)), (0, {}), output)
        self.assertGreaterEqual(cuts, 7)
        self.assertLess(cuts, 38)

    def test_runtime_rows_install_and_misdirected_rows_do_not(self):
        rig = self.rig()
        runtime = '/private/var/piano/npu-dsp/libc++.so.1'
        skel = '/private/var/piano/npu-dsp/libpiano_npu_skel.so'
        keyboard = '/Library/Input Methods/PianoTouchKeyboard.app/Contents/MacOS/PianoTouchKeyboard'
        code, output = self.live(rig, [tool(b'dsp', 'piano-npu-dsp', runtime), tool(b'skel', 'piano-ane-helper', skel), tool(b'keys', 'piano-osk', keyboard)])
        self.assertEqual(code, 0, output)
        self.assertEqual(tuple(rig.root(p).read_bytes() for p in (runtime, skel, keyboard)), (b'dsp', b'skel', b'keys'))
        tree = rig.files([tool(b'dsp', 'piano-npu-dsp', runtime)])
        good = tree['manifest.tsv'][0].decode()
        for bad in ('/private/var/piano/npu-dsp/../../db/x', '/System/Library/x', '/private/var/piano/other/x',
                    '/Library/Input Methods/Other App.app/Contents/MacOS/x'):
            (rig.tmp / 'stage/manifest.tsv').write_text(good.replace(runtime, bad))
            code, output = self.live(rig)
            self.assertEqual(code, 1, bad)
            self.assertIn('malformed or duplicate rows', output)
        (rig.tmp / 'stage/manifest.tsv').write_text(good)
        moved = rig.root('/private/var/piano/npu-dsp')
        moved.rename(rig.tmp / 'elsewhere')
        moved.symlink_to(rig.tmp / 'elsewhere')
        (rig.tmp / 'elsewhere/libc++.so.1').write_bytes(b'theirs')
        code, output = self.live(rig)
        self.assertEqual(code, 1, output)
        self.assertEqual((rig.tmp / 'elsewhere/libc++.so.1').read_bytes(), b'theirs')


if __name__ == '__main__':
    unittest.main()
