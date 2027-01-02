#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""One press on the glass is one tap (GitHub issue #55): thp_hold.cpp on piano-thp's finger processor, from its pinned source, with and
without patches/piano-thp-hold.patch. The source is fetched once into the temporary directory."""
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import inputs  # noqa: E402

BUILD = runpy.run_path(str(HERE.parent / 'build-environment'))
SOURCES = 'processor', 'nvt_touch_core', 'nvt_finger_filter', 'frame'


@unittest.skipUnless(shutil.which('c++'), 'needs a C++ compiler')
class Hold(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        pin = BUILD['thp_pin']()
        cls.checkout = Path(tempfile.gettempdir()) / f'piano-thp-{pin["commit"][:12]}'
        try:
            inputs.checkout('xiaomipad-8pro-mainline', pin, cls.checkout.parent, cls.checkout)
        except subprocess.CalledProcessError as error:
            raise unittest.SkipTest(f'no source of piano-thp: {error}') from None
        cls.folder = Path(tempfile.mkdtemp())
        cls.addClassCleanup(shutil.rmtree, cls.folder)

    def run_on(self, source, name):
        program = self.folder / name
        subprocess.run(['c++', '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-I', source / 'src',
                        '-I', HERE.parent / 'ui', HERE / 'thp_hold.cpp', *(source / f'src/{part}.cpp' for part in SOURCES), '-o', program], check=True)
        done = subprocess.run([program], capture_output=True, text=True)
        self.assertNotIn('runtime error', done.stderr)
        return done

    def test_a_contact_outlives_a_weak_frame_and_no_more(self):
        BUILD['thp_source'](self.checkout, self.folder / 'piano-thp')
        done = self.run_on(self.folder / 'piano-thp', 'patched')
        self.assertEqual((done.returncode, done.stderr), (0, ''), done.stdout)

    def test_without_the_patch_one_press_is_several(self):
        done = self.run_on(self.checkout / 'device/piano-thp', 'original')
        self.assertIn('WRONG: and one tap for the interface', done.stdout)


if __name__ == '__main__':
    unittest.main()
