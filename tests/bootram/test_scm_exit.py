#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""UEFI's TrustZone listeners go when macOS starts: PianoScmExit.h on the host, and its place in DarwinBoot's patch."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
PATCH = REPO / 'firmware/patches/darwinboot/0018-DarwinBoot-TrustZone-lets-go-of-UEFIs-listeners.patch'


class ScmExit(unittest.TestCase):
    def test_model(self):
        with tempfile.TemporaryDirectory() as directory:
            program = Path(directory) / 'scm-exit'
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', HERE / 'scm_exit.c',
                            '-o', program], check=True)
            subprocess.run([program], check=True)

    def test_place(self):
        """Armed before the map whose key ExitBootServices takes, disarmed on the way back to the menu."""
        text = PATCH.read_text()
        self.assertRegex(text, r'\+  PianoScmExitArm \(\);.*\n   Status = GetMap ')
        self.assertRegex(text, r'\n Fail:\n\+  PianoScmExitDisarm \(\);')
        self.assertEqual(len(re.findall(r'^\+.*PianoScmExit(?:Arm|Disarm) \(\)', text, re.M)), 2)


if __name__ == '__main__':
    unittest.main()
