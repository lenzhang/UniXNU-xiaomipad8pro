#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: yzddmr6/onepluspad-2pro-macos tests/image/test_project_links.py (972bd2b8372e9a31748e6fb1c43c2ed0f07f5545), adapted.
"""piano-setup-pages.sh on a scratch Data volume, with macOS's own part (the folder emptied at every start) played by rm: a system
that is not set up, its account, an account made later, other people's management, a change of macOS."""
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / 'piano-setup-pages.sh'
SHELLS = [shell for shell in ('/bin/sh', '/bin/dash', '/bin/zsh') if Path(shell).exists()]
DOMAIN = 'com.apple.SetupAssistant.managed'
EVERY = {'SkipSetupItems': ['All']}


class Tablet:
    """A Data volume, and what PianoHelper and macOS do to it at a start."""

    def __init__(self, tmp, shell='/bin/sh'):
        self.shell, self.root, self.bin, self.profiles = shell, tmp / 'root', tmp / 'bin', tmp / 'profiles.xml'
        self.pages = self.root / f'Library/Managed Preferences/{DOMAIN}.plist'
        self.finished = self.root / 'private/var/db/.AppleSetupDone'
        self.finished.parent.mkdir(parents=True)
        (self.root / 'Library').mkdir()
        self.bin.mkdir()
        self.profiles.write_text('There are no configuration profiles installed\n')
        self.stub('logger', 'exit 0')
        # As root sees the tablet's profiles; anything but this read is an error.
        self.stub('profiles', f'[ "$*" = "show -type configuration -output stdout-xml" ] || exit 64\ncat "{self.profiles}"')
        self.path = f'{self.bin}:/usr/bin:/bin:/usr/sbin:/sbin'

    def stub(self, name, body):
        (self.bin / name).write_text(f'#!/bin/sh\n{body}\n')
        (self.bin / name).chmod(0o755)

    def step(self, *args):
        return subprocess.run([self.shell, SCRIPT, *args], capture_output=True, text=True, timeout=30,
                              env={'PATH': self.path, 'PIANO_USERLAND_ROOT': str(self.root)})

    def start(self):
        """macOS empties Managed Preferences unless a profile manages the tablet, then the boot step runs."""
        if DOMAIN not in self.profiles.read_text() and self.pages.parent.exists():
            subprocess.run(['/bin/rm', '-rf', *self.pages.parent.iterdir()], capture_output=True)
        return self.step()

    def asked(self):
        """Whether Setup Assistant shows a new or upgraded account its pages (or, before setup, runs)."""
        return not self.finished.exists() or not self.pages.exists() or plistlib.loads(self.pages.read_bytes()) != EVERY

    def install_profile(self, pages):
        """ManagedClient writes the profile's values, unless a file it cannot replace is there."""
        self.profiles.write_text(f'<key>PayloadType</key><string>{DOMAIN}</string>')
        self.manage(pages)

    def manage(self, pages):
        try:
            self.pages.parent.mkdir(exist_ok=True)
            self.pages.write_bytes(plistlib.dumps({'SkipSetupItems': pages}))
        except PermissionError:
            pass

    def erase(self):
        if self.pages.exists():
            subprocess.run(['chflags', 'nouchg', self.pages], check=True)


@unittest.skipUnless(shutil.which('chflags'), 'needs the uchg flag of macOS')
class SetupPages(unittest.TestCase):
    def tablet(self, shell='/bin/sh'):
        folder = tempfile.TemporaryDirectory(prefix='setup-pages-')
        self.addCleanup(folder.cleanup)
        tablet = Tablet(Path(folder.name), shell)
        self.addCleanup(tablet.erase)
        return tablet

    def ok(self, result, said=''):
        self.assertEqual((result.returncode, result.stderr), (0, ''), result.stdout)
        self.assertIn(said, result.stdout)
        return result

    def test_a_system_that_is_not_set_up_runs_setup_assistant(self):
        for shell in SHELLS:
            with self.subTest(shell=shell):
                tablet = self.tablet(shell)
                self.assertEqual(self.ok(tablet.start()).stdout, '')
                self.assertFalse(tablet.pages.parent.exists())
                self.assertTrue(tablet.asked())
                tablet.finished.touch()   # Setup Assistant ends
                self.ok(tablet.start(), 'skip the pages')
                self.assertFalse(tablet.asked())

    def test_the_pages_stay_skipped_for_new_accounts_and_a_new_macos(self):
        for shell in SHELLS:
            with self.subTest(shell=shell):
                tablet = self.tablet(shell)
                tablet.finished.touch()
                self.ok(tablet.start())
                first = tablet.pages.stat()
                self.assertEqual(plistlib.loads(tablet.pages.read_bytes()), EVERY)
                # Setup Assistant reads it as the account, whoever that is.
                self.assertEqual((first.st_mode & 0o777, tablet.pages.parent.stat().st_mode & 0o777), (0o644, 0o755))
                for _ in range(2):   # the start after an account was made, the start of another macOS on the same Data volume
                    self.assertEqual(self.ok(tablet.start()).stdout, '')
                    self.assertFalse(tablet.asked())
                self.assertEqual(tablet.pages.stat().st_ino, first.st_ino)

    def test_a_file_without_its_flag_gets_it_back(self):
        tablet = self.tablet()
        tablet.finished.touch()
        self.ok(tablet.start())
        tablet.erase()   # the power went between the two steps
        self.ok(tablet.step())
        self.ok(tablet.start())
        self.assertFalse(tablet.asked())

    def test_a_step_the_emptied_folder_interrupted_fails_and_runs_again(self):
        tablet = self.tablet()
        tablet.finished.touch()
        tablet.stub('chflags', 'rm -f "$2"; exec /usr/bin/chflags "$@"')   # macOS empties the folder between the two
        result = tablet.step()
        self.assertEqual(result.returncode, 1)   # PianoHelper starts a failed ONLY_ONCE task again
        (tablet.bin / 'chflags').unlink()
        self.ok(tablet.step())
        self.assertFalse(tablet.asked())

    def test_pages_set_by_somebody_else_are_left_alone(self):
        tablet = self.tablet()
        tablet.finished.touch()
        tablet.manage(['Siri'])
        self.ok(tablet.step(), 'left alone')
        self.assertEqual(plistlib.loads(tablet.pages.read_bytes()), {'SkipSetupItems': ['Siri']})
        tablet.pages.write_bytes(b'')   # and still not ours: nothing is flagged
        self.ok(tablet.step(), 'left alone')
        tablet.pages.unlink()

    def test_a_profile_wins_before_and_after(self):
        for already in (False, True):
            with self.subTest(already=already):
                tablet = self.tablet()
                tablet.finished.touch()
                if already:
                    self.ok(tablet.start())
                tablet.install_profile(['Siri'])
                for _ in range(2):   # our file goes at the first start, the profile's is there from the next composition on
                    self.ok(tablet.start())
                    tablet.manage(['Siri'])
                self.assertEqual(plistlib.loads(tablet.pages.read_bytes()), {'SkipSetupItems': ['Siri']})
                tablet.profiles.write_text('')   # the profile is removed
                self.ok(tablet.start(), 'skip the pages')
                self.assertFalse(tablet.asked())

    def test_a_setup_started_over_gets_its_pages_back(self):
        tablet = self.tablet()
        tablet.finished.touch()
        self.ok(tablet.start())
        tablet.finished.unlink()
        self.ok(tablet.start(), 'setup is not finished')
        self.assertFalse(tablet.pages.exists())

    def test_remove_takes_only_our_file(self):
        tablet = self.tablet()
        tablet.finished.touch()
        self.ok(tablet.start())
        self.ok(tablet.step('--remove'), 'the unit is removed')
        self.assertFalse(tablet.pages.exists())
        self.assertEqual(self.ok(tablet.step('--remove')).stdout, '')
        tablet.manage(['Siri'])
        self.ok(tablet.step('--remove'))
        self.assertTrue(tablet.pages.exists())
        self.assertEqual(tablet.step('--help').returncode, 64)


if __name__ == '__main__':
    unittest.main()
