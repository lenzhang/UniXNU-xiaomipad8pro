#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Offline: the boot join when the driver, its interface, airportd, locationd or the network come late, or somebody else decides."""
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
FLAGS = ['-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
FRAMEWORKS = [word for name in ('Foundation', 'CoreWLAN', 'Security', 'CoreLocation', 'IOKit') for word in ('-framework', name)]


class LateJoin(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name)      # mode 700, as the profile's directory must be

    def run_ok(self, *command):
        done = subprocess.run([str(c) for c in command], capture_output=True, text=True, timeout=300)
        self.assertEqual(done.returncode, 0, f'{done.stdout[-3000:]}\n{done.stderr[-3000:]}')
        return done.stdout + done.stderr

    def test_scenarios(self):
        driver, program = self.path / 'driver.o', self.path / 'late_join'
        # -idirafter: the repository's file `version` must not hide libc++'s <version>
        self.run_ok('xcrun', 'clang++', '-std=c++20', *FLAGS, '-idirafter', ROOT, '-c', HERE / 'driver_host.cpp', '-o', driver)
        self.run_ok('xcrun', 'clang', *FLAGS, '-fobjc-arc', '-I', ROOT, HERE / 'late_join_host.m', driver, *FRAMEWORKS,
                    '-lc++', '-o', program)
        output = self.run_ok(program, self.path / 'profile')
        self.assertIn('late_join_host: 31 scenarios passed', output)
        self.assertNotIn('fixture-secret', output)      # neither the name nor the password, also not from an NSError

    def test_child(self):
        profile, program = self.path / 'profile', self.path / 'child'
        profile.write_text('ssid=fixture\nsecurity=open\n')
        self.run_ok('xcrun', 'clang', *FLAGS, '-fobjc-arc', '-I', ROOT, HERE / 'child_host.m', *FRAMEWORKS, '-o', program)
        self.run_ok(program, profile)



if __name__ == '__main__':
    unittest.main()
