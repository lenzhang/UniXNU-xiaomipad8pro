#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A tablet with piano-ddr-max gets its DRAM limit before the kernel is read: PianoDdrHold.h on the host, its place in DarwinBoot's patch,
and the gears, which the installer, the loader and the kernel each name."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
PATCH = REPO / 'firmware/patches/darwinboot/0019-DarwinBoot-the-DRAM-stays-below-a-tablets-bad-gear.patch'
RPMH = REPO / 'package/PianoA830/adreno830/platform/sm8750'
sys.path.insert(0, str(REPO / 'tooling/linux-build'))
import memory_check   # noqa: E402


class DdrHold(unittest.TestCase):
    def test_model(self):
        with tempfile.TemporaryDirectory() as directory:
            program = Path(directory) / 'ddr-hold'
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-I', RPMH,
                            HERE / 'ddr_hold.c', RPMH / 'Sm8750AossQmp.c', '-o', program], check=True)
            gears = subprocess.run([program], check=True, capture_output=True, text=True).stdout.split()
        self.assertEqual([int(mhz) for mhz in gears], list(memory_check.TABLE))
        kernel = re.search(r'DdrMhz\[\] = \{([^}]*)\}', (RPMH / 'Sm8750Rpmh.c').read_text())[1]
        self.assertEqual([int(mhz) for mhz in kernel.split(',')], list(memory_check.TABLE))

    def test_place(self):
        """Once, as soon as the line is known: before the first file is opened."""
        text = PATCH.read_text()
        self.assertRegex(text, r'CommandLine\[Index\] = .*\n     \}\n   \}\n\+  PianoDdrHold \(CommandLine\);.*\n   Root = NULL;')
        self.assertEqual(text.count('PianoDdrHold ('), 1)


if __name__ == '__main__':
    unittest.main()
