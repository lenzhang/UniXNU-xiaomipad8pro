#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""ArmCpu patch 0008 defaults the boot self-IPI on; the armcpu series applies to the pinned source.

The pinned ArmCpu source is read from ARMCPU_SOURCE (a local ArmCpu Git mirror), else from
K27_PLATFORM_SOURCE_ROOT (the build's mirror directory), else fetched from the pin's own Git URL as the
kernel build does on a fresh checkout.
"""

import importlib
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
driver = importlib.import_module('build-kernel')
source = driver.source
SERIES = 'armcpu/0008-self-ipi-default-on.patch'
JUNE = ('static bool gSelfIpi = true;', 'unsigned selfIpi = 1;', 'gSelfIpi = selfIpi != 0;')
PINNED = ('static bool gSelfIpi = false;', 'unsigned selfIpi = 0;', 'gSelfIpi = selfIpi == 1;')
PARSE = 'PE_parse_boot_argn ("armcpu-self-ipi", &selfIpi, sizeof (selfIpi));'
SITES = 'if (gSelfIpi) { signalCPU (this); }'


def matching(lines, text):
    return [line for line in lines if line.strip().startswith(text)]


class ArmCpuSelfIpiDefault(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = TemporaryDirectory(prefix='armcpu-self-ipi-')
        cls.addClassCleanup(scratch.cleanup)
        cls.root = Path(scratch.name)
        pins = driver.inputs.source_pins()
        mirror = None
        local = os.environ.get('ARMCPU_SOURCE')
        if local:
            mirror = cls.root / 'mirror'
            mirror.mkdir()
            (mirror / 'ArmCpu').symlink_to(Path(local).resolve(strict=True))
        elif os.environ.get('K27_PLATFORM_SOURCE_ROOT'):
            mirror = Path(os.environ['K27_PLATFORM_SOURCE_ROOT']).resolve(strict=True)
        cls.series = [entry for entry in source.patch_plan(None, 'k273', 'native-wc-options', 66)
                      if entry['path'].startswith('armcpu/')]
        cls.without = cls.materialize('without-0008', pins, mirror)
        cls.apply(cls.without, [entry for entry in cls.series if entry['path'] != SERIES])
        cls.daily = cls.materialize('daily', pins, mirror)
        cls.apply(cls.daily, cls.series)

    @classmethod
    def materialize(cls, name, pins, mirror):
        checkout = cls.root / name
        driver.materialize_pin(checkout, 'ArmCpu', pins, mirror)
        return checkout

    @classmethod
    def apply(cls, checkout, entries):
        for entry in entries:
            subprocess.run([*source.GIT, '-C', str(checkout), 'apply', '--index', '-'],
                           input=source.verified_patch(entry, None, None), env=source.GIT_ENV, check=True)

    def test_plan_includes_self_ipi_and_timer_correction(self):
        paths = [entry['path'] for entry in self.series]
        self.assertEqual([Path(path).name[:4] for path in paths[:9]], [f'{number:04d}' for number in range(1, 10)])
        self.assertEqual(paths[7], SERIES)
        self.assertEqual(paths[8], 'armcpu/0009-timer-stats-mach-timebase.patch')

    def test_0008_changes_the_three_self_ipi_lines_and_nothing_else(self):
        without = (self.without / 'ArmCpu.cpp').read_text().splitlines()
        daily = (self.daily / 'ArmCpu.cpp').read_text().splitlines()
        for old, new in zip(PINNED, JUNE):
            self.assertEqual((len(matching(without, old)), len(matching(without, new))), (1, 0), old)
            self.assertEqual((len(matching(daily, old)), len(matching(daily, new))), (0, 1), new)
        self.assertEqual(len(without), len(daily))
        changed = [index for index, (old, new) in enumerate(zip(without, daily)) if old != new]
        self.assertEqual(len(changed), 3)
        for index, (old, new) in zip(changed, zip(PINNED, JUNE)):
            self.assertTrue(without[index].strip().startswith(old) and daily[index].strip().startswith(new))

    def test_the_boot_argument_still_disables_the_self_ipi(self):
        text = (self.daily / 'ArmCpu.cpp').read_text()
        self.assertEqual(text.count(SITES), 2)  # the secondary and the boot core's initCPU
        definition = matching(text.splitlines(), JUNE[0])
        block = re.search(r'^  unsigned selfIpi = 1;\n  ' + re.escape(PARSE) + r'\n  gSelfIpi = selfIpi != 0;\n',
                          text, re.MULTILINE)
        self.assertEqual(len(definition), 1)
        self.assertIsNotNone(block)
        fixture = self.root / 'self-ipi.cpp'
        fixture.write_text('''#include <cstring>
static bool present = false;
static unsigned value = 0;
extern "C" int PE_parse_boot_argn (const char *name, void *out, int size) {
  (void)size;
  if (strcmp (name, "armcpu-self-ipi") != 0 || !present) { return 0; }  // the kernel leaves the value alone
  memcpy (out, &value, sizeof (value));
  return 1;
}
''' + definition[0] + '''
static bool boot (bool given, unsigned arg) {
  present = given;
  value = arg;
''' + block.group() + '''
  return gSelfIpi;
}
int main () {
  if (!gSelfIpi) { return 1; }           // no start() yet: on, the June default
  if (!boot (false, 0)) { return 2; }    // no argument: on
  if (boot (true, 0)) { return 3; }      // armcpu-self-ipi=0: off
  if (!boot (true, 1)) { return 4; }     // armcpu-self-ipi=1: on
  if (!boot (true, 2)) { return 5; }     // any other value: on, as in the June source
  return 0;
}
''')
        binary = self.root / 'self-ipi'
        subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', str(fixture), '-o', str(binary)],
                       check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()
