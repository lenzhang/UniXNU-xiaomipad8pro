#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run tooling/k27/kmem-window-check.c: the kmem window at kmem_range_init against its claims, today and after the fix.

Before (the static kernel linked at -64 GiB) the pad2 L0 row reproduces the panic's claim 0x55555554e41cc000 bit for bit
and the rows that booted boot; A (k27 0142: the kernel relinked at the bottom of the window, 0xffffffe001004000) fits
every row at the boot's and at the worst physmap slide; B (the zones and compressor claims cut) fits pad2 L0 with 2 GiB
left at the worst slide. The link address the check models is the one the build links at (tooling/kernel/native-make.sh,
tooling/kc/kc_layout.py LINK_BASE, the k27 0142 makefile defaults).

    test-kmem-window-check.py
"""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
SOURCE = HERE / 'kmem-window-check.c'
sys.path.insert(0, str(REPO / 'tooling/kc'))
import kc_layout  # noqa: E402


def run_check():
    with tempfile.TemporaryDirectory(prefix='kmem-window-') as scratch:
        binary = Path(scratch) / 'kmem-window-check'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-o', binary, SOURCE],
                       check=True)
        result = subprocess.run([binary], capture_output=True, text=True)
    return result.returncode, result.stdout


def row(out, name, layout, slide):
    pattern = rf'^{re.escape(name)}\s+{layout}\s+{slide}\s+(.*)$'
    match = re.search(pattern, out, re.M)
    if not match:
        raise AssertionError(f'no row {name} {layout} {slide}')
    return match.group(1)


class KmemWindowCheck(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.rc, cls.out = run_check()

    def test_every_assertion_holds(self):
        self.assertEqual(self.rc, 0, self.out)
        self.assertIn('PASS: 0 failure(s)', self.out)

    def test_before_reproduces_the_l0_panic_bit_for_bit(self):
        self.assertIn('reverse-solve: E in [5698584577, 5698600960]', self.out)
        line = row(self.out, 'pad2 L0 23.1GB universal', 'before', 'boot')
        self.assertIn('0x55555554e41cc000', line)
        self.assertIn('WRAP', line)
        self.assertIn('PANIC, claim == 0x55555554e41cc000 bit for bit', line)

    def test_before_boots_the_units_that_booted(self):
        for name in ('pad2 L2 13.95GB', 'pad1 L0 14.7GB'):
            self.assertTrue(row(self.out, name, 'before', 'boot').endswith('boots'), name)

    def test_a_fits_every_row_at_every_slide(self):
        for name in ('pad2 L0 23.1GB universal', 'pad2 L2 13.95GB', 'pad1 L0 14.7GB', '24GB all RAM, PA span',
                     '24GB all RAM, L0 model', 'stress: span = all PA'):
            for slide in ('boot', 'worst'):
                with self.subTest(name=name, slide=slide):
                    self.assertTrue(row(self.out, name, 'A', slide).endswith('boots'))
        free = float(row(self.out, 'pad2 L0 23.1GB universal', 'A', 'worst').split()[2])
        self.assertGreater(free, 20.0)

    def test_b_leaves_two_gib_on_l0_at_the_worst_slide(self):
        free = float(row(self.out, 'pad2 L0 23.1GB universal', 'B', 'worst').split()[2])
        self.assertGreaterEqual(free, 2.0)

    def test_the_relink_is_relative_for_start_s(self):
        lines = re.findall(r'bytes_mapped = .* = ([\d.]+) GiB before, ([\d.]+) GiB after .* pool (\d+) pages before, (\d+) after',
                           self.out)
        self.assertEqual(len(lines), 6)
        for before, after, pages_before, pages_after in lines:
            self.assertEqual(before, after)
            self.assertLessEqual(int(pages_after), min(int(pages_before), 64))

    def test_the_model_links_where_the_build_links(self):
        text = SOURCE.read_text()
        link = int(re.search(r'#define LINK_A\s+(0x[0-9a-f]+)ull', text).group(1), 16)
        self.assertEqual(link, kc_layout.LINK_BASE)
        make = (REPO / 'tooling/kernel/native-make.sh').read_text()
        self.assertIn(f'ARM64_LINK_ADDR={link:#x}', make)
        self.assertEqual(link & 0x1fffff, 0x4000)              # the same offset in its 2 MiB block as before
        self.assertEqual(link & ~0x1fffff, 0xffffffe000000000 + (16 << 20))


if __name__ == '__main__':
    unittest.main()
