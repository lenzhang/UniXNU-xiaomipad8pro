#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
"""piano-airdrop-defaults.sh against macOS's own defaults, on a preference file of a temporary directory."""
import plistlib
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / 'piano-airdrop-defaults.sh'
DOMAIN = '/Library/Preferences/com.apple.Sharing'


@unittest.skipUnless(Path('/usr/bin/defaults').is_file(), 'requires macOS defaults')
class AirDropDefaults(unittest.TestCase):
    def boots(self, prefs, before, count=1):
        """What `count` boots log, and the preferences they leave."""
        if before is not None:
            prefs.write_bytes(plistlib.dumps(before))
        script = SCRIPT.read_text()
        self.assertEqual(script.count(f'airdrop={DOMAIN}\n'), 1)
        self.assertEqual(script.count(DOMAIN), 1)
        script = script.replace(f'airdrop={DOMAIN}\n', f'airdrop={shlex.quote(str(prefs.with_suffix("")))}\n')
        script = script.replace('/usr/bin/logger -t piano-airdrop-defaults', 'echo')
        logs = []
        for _ in range(count):
            run = subprocess.run(['/bin/sh', '-c', script], capture_output=True, text=True, timeout=30)
            self.assertEqual((run.returncode, run.stderr), (0, ''))
            logs += run.stdout.splitlines()
        return logs, plistlib.loads(prefs.read_bytes())

    def test_an_unset_key_becomes_off_once_and_the_other_keys_stay(self):
        others = {'DiscoverableMode': 'Contacts Only', 'nested': {'keep': [1, 2]}}
        for before in (None, {}, others):   # a new installation, and an existing one
            with self.subTest(before=before), tempfile.TemporaryDirectory(prefix='airdrop-', dir='/tmp') as tmp:
                prefs = Path(tmp).resolve() / 'com.apple.Sharing.plist'
                logs, after = self.boots(prefs, before, count=2)
                self.assertEqual(logs, ['PINPairingAirDrop: unset -> false'])
                self.assertIs(after.pop('PINPairingAirDrop'), False)
                self.assertEqual(after, before or {})

    def test_the_users_choice_stands(self):
        for choice in (True, False, 1, 0):
            with self.subTest(choice=choice), tempfile.TemporaryDirectory(prefix='airdrop-', dir='/tmp') as tmp:
                prefs = Path(tmp).resolve() / 'com.apple.Sharing.plist'
                prefs.write_bytes(plistlib.dumps({'PINPairingAirDrop': choice}))
                stamp = prefs.stat().st_mtime_ns
                logs, after = self.boots(prefs, None, count=2)
                self.assertEqual(logs, [])
                self.assertEqual((after, prefs.stat().st_mtime_ns), ({'PINPairingAirDrop': choice}, stamp))

    def test_only_that_key_is_written(self):
        writes = [line for line in SCRIPT.read_text().splitlines() if 'defaults write' in line]
        self.assertEqual(len(writes), 1)
        self.assertIn('PINPairingAirDrop -bool false', writes[0])
        # With DisableScanEnhancements set, Classic inquiry ends in error 0x1 and pairing in 0x1f.
        self.assertNotIn('MobileBluetooth', SCRIPT.read_text())


if __name__ == '__main__':
    unittest.main()
