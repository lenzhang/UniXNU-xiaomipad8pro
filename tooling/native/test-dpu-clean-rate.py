#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""dpu-clean-rate.py on lines of both kernels, a second boot in one file, a cut sample and a file without samples."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOL = Path(__file__).with_name('dpu-clean-rate.py')


def old(shown, check, pixel=6103, attrs=0):
    return (f'PianoDpu: flips: 9 in the last 60 s ({shown} in all: slots 0 cPianoDpu: clean: shown {shown} maps 3 evictions 0 passes 3 init 3 '
            f'skip {shown - 3 - attrs} failed 0 alias-failed 0 without 0\n'
            f'PianoDpu: clean: fallback forced 0 handoff 0 unknown-mode 0 mode 0 attrs {attrs} backing 0 init-clean 0\n'
            f'PianoDpu: clean: pixel-us {pixel} check-us {check}\n')


def new(shown, check, renewed=0, attrs=0, pixel=6103, prefix='PianoDpu: '):
    return (f'{prefix}clean: shown {shown} maps 3 evictions 0 passes 3 init 3 renewed {renewed} skip {shown - 3 - attrs} failed 0\n'
            f'{prefix}clean: fallback handoff 0 unknown-mode 0 mode 0 generation 0 attrs {attrs} backing 0 init-clean 0\n'
            f'{prefix}clean: pixel-us {pixel} check-us {check}\n')


class CleanRateTests(unittest.TestCase):
    def run_tool(self, text, *args):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'console'
            path.write_text(text)
            return subprocess.run([sys.executable, TOOL, path, *args], capture_output=True, text=True)

    def test_old_lines(self):
        result = self.run_tool('noise\n' + old(1000, 300_000) + old(1010, 400_000) + old(2010, 700_000))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('boot 1: shown 1010 maps 0 evictions 0 init 0 renewed 0 skip 1010 failed 0; cleaned by row: none', result.stdout)
        self.assertIn('check 396.04 us and clean 0.00 us', result.stdout)
        self.assertIn('over 1 intervals: 300.00 / 300.00 / 300.00 us', result.stdout)   # the interval of 10 frames is left out

    def test_new_lines(self):
        for prefix in ('PianoDpu: ', ''):   # the console, the snapshot
            result = self.run_tool(new(1000, 3000, prefix=prefix) + new(2000, 5000, renewed=3, attrs=500, pixel=1_006_103, prefix=prefix))
            self.assertIn('renewed 3 skip 500 failed 0; cleaned by row: attrs 500', result.stdout)
            self.assertIn('check 2.00 us and clean 1000.00 us', result.stdout)

    def test_two_boots_and_a_cut_sample(self):
        cut = old(1500, 1).splitlines(True)[0]
        result = self.run_tool(old(1000, 300_000) + cut + old(2000, 600_000) + new(100, 500) + new(300, 900))
        self.assertIn('boot 1: shown 1000 ', result.stdout)
        self.assertIn('boot 2: shown 200 ', result.stdout)
        self.assertIn('check 2.00 us', result.stdout)

    def test_nothing(self):
        for text in ('', old(1000, 5)):
            self.assertEqual(self.run_tool(text).returncode, 1)


if __name__ == '__main__':
    unittest.main()
