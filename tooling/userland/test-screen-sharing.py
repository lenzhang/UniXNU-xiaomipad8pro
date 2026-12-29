#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos tests/image/test_project_links.py, commit 46ac874ab34fbddc088c3e74c7f4db29247c1ef2
"""Host tests for piano-screen-sharing.sh: the real script and the real `defaults` on a scratch preference domain, started by the
real PianoHelper. The Screen Sharing host, its viewer and the encoder are stand-ins; a tablet decides what screensharingd does."""
import importlib.util
from pathlib import Path
import plistlib
import re
import shlex
import subprocess
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SCRIPT = HERE / 'piano-screen-sharing.sh'
DOMAIN = '/Library/Preferences/com.apple.ScreenSharingServer'
KEY = 'preventHighPerformanceConnections'
WRITE = f'defaults write {DOMAIN} hostSettings -dict-add {KEY} -bool true'

spec = importlib.util.spec_from_file_location('startup_jobs', HERE / 'test-startup-jobs.py')
startup = importlib.util.module_from_spec(spec)
spec.loader.exec_module(startup)


def encoder_profiles():
    """The HEVC profiles the tablet's encoder really offers VideoToolbox."""
    source = (ROOT / 'package/PianoVideo/vt/PianoVideoVTEncodeWire.h').read_text()
    return re.findall(r'\{"(HEVC_\w+)"', source[source.index(' HevcProfileLevels[]'):].split('};')[0])


def connect(prefs):
    """A viewer that takes the best mode offered: 'black' if the encoder then refuses the mode's profile."""
    offered = ['Standard'] + ['High Performance'] * (not prefs.get('hostSettings', {}).get(KEY, False))
    if offered[-1] == 'High Performance' and 'HEVC_Main444_AutoLevel' not in encoder_profiles():
        return 'black'
    return offered[-1]


class ScreenSharing(unittest.TestCase):
    runtime, await_lines = startup.StartupJobs.runtime, startup.StartupJobs.await_lines   # the real PianoHelper, a scratch table

    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='piano-sharing-', dir='/tmp')   # where cfprefsd can write for any user
        self.addCleanup(temp.cleanup)
        self.tmp = Path(temp.name).resolve()
        self.domain, self.calls = self.tmp / 'com.apple.ScreenSharingServer', self.tmp / 'calls'
        self.plist = Path(f'{self.domain}.plist')
        text = SCRIPT.read_text()
        self.assertEqual(text.count(f'={DOMAIN}\n'), 1)
        text = text.replace(DOMAIN, str(self.domain))
        # Every program the script calls is recorded; one it is not known to call is missing here and fails the test.
        for tool, action in (('defaults', 'exec /usr/bin/defaults "$@"'), ('grep', 'exec /usr/bin/grep "$@"'), ('logger', ':')):
            startup.fixtures.write(self.tmp / tool, f'#!/bin/sh\necho "{tool} $*" >> {shlex.quote(str(self.calls))}\n{action}\n', 0o755)
            text = text.replace(f'/usr/bin/{tool} ', f'{self.tmp / tool} ')
        self.assertNotIn('bin/', text.split('\n', 1)[1].replace('/usr/local/libexec', ''))
        self.program = startup.fixtures.write(self.tmp / 'piano-screen-sharing', text, 0o755)

    def boot(self):
        self.calls.write_text('')
        subprocess.run([self.program], check=True, timeout=30, env={'PATH': '/nonexistent'})
        return self.calls.read_text().replace(str(self.domain), DOMAIN).splitlines()

    def prefs(self):
        return plistlib.loads(self.plist.read_bytes())

    def test_a_new_installation_offers_standard_only(self):
        self.assertEqual(connect({}), 'black')
        self.assertIn(WRITE, self.boot())
        self.assertEqual(self.prefs(), {'hostSettings': {KEY: True}})
        self.assertEqual(connect(self.prefs()), 'Standard')

    def test_an_existing_installation_keeps_every_other_setting(self):
        host = {'preventCopyFilesFromHost': False, 'number': 7, 'text': 'a b', 'nested': {'list': [1, True, b'x']}}
        other = {'access': ['someone'], 'enabled': False, 'count': 3}
        for before in ({}, {KEY: False}):
            with self.subTest(before=before):
                self.plist.write_bytes(plistlib.dumps({**other, 'hostSettings': {**host, **before}}))
                self.assertEqual(connect(self.prefs()), 'black')
                self.assertIn(WRITE, self.boot())
                self.assertEqual(plistlib.dumps(self.prefs()), plistlib.dumps({**other, 'hostSettings': {**host, KEY: True}}))
                self.assertEqual(connect(self.prefs()), 'Standard')

    def test_it_starts_no_service_and_the_next_boot_writes_nothing(self):
        # No launchctl, no permission tool: one read, one write, one log line, all about this one key.
        self.assertCountEqual(self.boot(), [f'defaults read {DOMAIN} hostSettings', f'grep -q {KEY} = 1;', WRITE,
                                            f'logger -t piano-screen-sharing {DOMAIN} {KEY}'])
        state = self.plist.read_bytes(), self.plist.stat().st_mtime_ns
        self.assertCountEqual(self.boot(), [f'defaults read {DOMAIN} hostSettings', f'grep -q {KEY} = 1;'])
        self.assertEqual((self.plist.read_bytes(), self.plist.stat().st_mtime_ns), state)

    def test_the_helper_runs_it_once_and_again_after_a_failed_write(self):
        real = (self.tmp / 'defaults').read_text()
        startup.fixtures.write(self.tmp / 'defaults', real.replace('\nexec', f'\n[ "$1" = read ] || [ -e {self.tmp}/failed ] || '
                               f'{{ : > {self.tmp}/failed; exit 1; }}\nexec'), 0o755)
        _, helper = self.runtime('helper', [('sharing', 'AT_LOAD | ONLY_ONCE', 0, 0, [self.program])])
        write = WRITE.replace(DOMAIN, str(self.domain))
        for _ in range(2):   # the second helper finds the task done in this boot
            with subprocess.Popen([helper, 'session'], start_new_session=True) as proc:
                try:
                    self.await_lines(self.calls, {write: 2, f'logger -t piano-screen-sharing {self.domain} {KEY}': 1})
                    time.sleep(0.4)
                finally:
                    proc.terminate()
                    self.assertEqual(proc.wait(timeout=10), 0)
        self.assertEqual(self.calls.read_text().splitlines().count(write), 2)
        self.assertEqual(connect(self.prefs()), 'Standard')

    def test_the_kit_installs_it_and_leaves_the_preferences_and_services_to_the_boot(self):
        fixtures, stage, dest = startup.fixtures, startup.stage, '/usr/local/libexec/piano-screen-sharing'
        startup.compile_program(startup.JOBS / 'test-scheduler.c', self.tmp / 'scheduler')
        [row] = [row for row in startup.inventory(self.tmp / 'scheduler') if row[1] == 'com.unixnu.piano-screen-sharing']
        self.assertEqual((row[0], int(row[2]), row[11:]), ('system', 1 | 2, [dest]))   # at load, once a boot
        plan = stage.load_manifest(ROOT / 'configs/userland.toml')
        plan['units'] = [unit for unit in plan['units'] if unit['name'] == 'piano-screen-sharing']
        self.assertEqual([unit['on'] for unit in plan['units']], [True])
        rig = fixtures.Rig(self.tmp / 'rig', '/bin/sh')
        stage.sync_tree(rig.tmp / 'stage', stage.staging_tree(plan, stage.build_all(plan, rig.tmp / 'build')))
        before = plistlib.dumps({'hostSettings': {'preventCopyFilesFromHost': True}})
        prefs = fixtures.write(rig.root(f'{DOMAIN}.plist'), before)
        for mode in ('--boot', '--live', '--check'):
            status, text = rig.run(mode)
            self.assertEqual(status, 0, text)
            self.assertFalse([call for call in rig.calls if 'screensharing' in call.lower()])
        self.assertEqual((rig.root(dest).read_bytes(), rig.root(dest).stat().st_mode & 0o777), (SCRIPT.read_bytes(), 0o755))
        self.assertEqual(prefs.read_bytes(), before)


if __name__ == '__main__':
    unittest.main()
