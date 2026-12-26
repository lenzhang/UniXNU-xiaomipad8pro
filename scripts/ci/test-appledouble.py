#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""FS1 precondition only. A preprocessor result never establishes Finder behavior."""
import importlib
from pathlib import Path
import subprocess
import sys
import unittest

import appledouble

ROOT = Path(__file__).resolve().parents[2]


class ConfigTests(unittest.TestCase):
    def test_generated_macro_dump(self):
        for option, state in [('', 'absent'), ('#define CONFIG_APPLEDOUBLE 0', 'off'),
                              ('#define CONFIG_APPLEDOUBLE 1', 'on')]:
            with self.subTest(option=option):
                source = '#define CONFIG_ARM_PFZ 1\n#define CONFIG_APPLEDOUBLE_OTHER 1\n' + option + '\n'
                dump = subprocess.check_output(['cc', '-E', '-dM', '-x', 'c', '-'], input=source, text=True)
                self.assertEqual(appledouble.state(dump), state)

    def test_wrong_evidence_is_void(self):
        for text in ('', '+#  FILESYS_BASE = [ config_appledouble ]',
                     '#define CONFIG_APPLEDOUBLE 0\n#define CONFIG_APPLEDOUBLE 1',
                     '#define CONFIG_APPLEDOUBLE MAYBE'):
            with self.subTest(text=text), self.assertRaises(ValueError):
                appledouble.state(text)

    def test_active_development_series(self):
        # Read the real, ordered private-build plan without staging XNU.
        sys.path.insert(0, str(ROOT / 'tooling/kernel'))
        source = importlib.import_module('k27-source')
        plan = source.patch_plan(None, 'k273', 'native', 66)
        names = [row['path'] for row in plan if row['path'] not in source.held_patches()]
        base = 'k27/0156-k27-shared-auth-and-desktop.patch'
        pfz = 'k27/0163-k27-piano-pfz-commpage-and-specres.patch'
        self.assertLess(names.index(base), names.index(pfz))
        self.assertIn('KERNEL_CONFIGS=DEVELOPMENT', (ROOT / 'tooling/kernel/native-make.sh').read_text())
        self.assertIn('FILESYS_DEV =    [ FILESYS_BASE', (ROOT / 'patches' / base).read_text())
        self.assertIn('MACH_DEV =       [ MACH_BASE config_arm_pfz', (ROOT / 'patches' / pfz).read_text())


if __name__ == '__main__':
    unittest.main()
