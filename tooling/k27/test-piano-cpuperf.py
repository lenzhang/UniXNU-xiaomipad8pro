#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Checks for k27 0164-0167 (CPU hot paths).

Without arguments: the patch files exist and carry their key lines. With a staged XNU tree (daily-kernel.sh xnu):
the tree has each change and none of the old forms is left.

    python3 tooling/k27/test-piano-cpuperf.py [XNU]
"""

from pathlib import Path
import re
import sys
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCHES = REPO / 'patches/k27'
XNU = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else None


def patch(number):
    found = sorted(PATCHES.glob(f'{number}-k27-*.patch'))
    if len(found) != 1:
        raise AssertionError(f'{number}: expected one patch, found {len(found)}')
    return found[0].read_text()


def added(text):
    return '\n'.join(line[1:] for line in text.splitlines() if line.startswith('+') and not line.startswith('+++'))


class PatchFiles(unittest.TestCase):
    def test_0164_user_ssbs(self):
        text = added(patch('0164'))
        self.assertIn('PSR64_USER64_DEFAULT | os_atomic_load(&piano_user_ssbs64, relaxed)', text)
        self.assertEqual(text.count('PSR64_USER64_DEFAULT | os_atomic_load(&piano_user_ssbs64'), 2)
        self.assertIn('piano_user_ssbs', text)
        self.assertIn('ID_AA64PFR1_EL1_SSBS', patch('0164'))

    def test_0165_inner_shareable(self):
        text = added(patch('0165'))
        self.assertRegex(text, r'#define SH_OUTER_MEMORY 0x3\b')
        self.assertEqual(text.count('TCR_SH0_INNER'), 2)
        self.assertEqual(text.count('TCR_SH1_INNER'), 2)

    def test_0166_global_shared_region(self):
        text = added(patch('0166'))
        self.assertIn('#if defined(XNU_VM_GUEST) && !XNU_VM_GUEST', text)
        self.assertIn('#define HAS_16BIT_ASID 1', text)
        self.assertIn('virt_idle_stats_period, "pc-sample"', text)

    def test_0167_config(self):
        text = patch('0167')
        self.assertIn('+#  IOKIT_DEV =      [ IOKIT_BASE ]', text)
        self.assertIn('+#  LIBKERN_DEV =    [ LIBKERN_BASE ]', text)
        self.assertIn('config_skip_precise_user_kernel_time', added(text))
        self.assertIn('#if IOTRACKING', added(text))

    def test_notice(self):
        notice = (PATCHES / 'NOTICE.md').read_text()
        for number in ('0164', '0165'):
            self.assertRegex(notice, rf'- {number} .*sqlsec/Snapdragon-Hackintosh')


@unittest.skipUnless(XNU, 'no staged XNU tree given')
class StagedTree(unittest.TestCase):
    def read(self, path):
        return (XNU / path).read_text()

    def test_ssbs(self):
        status = self.read('osfmk/arm64/status.c')
        self.assertNotRegex(status, r'cpsr\s*=\s*PSR64_USER64_DEFAULT;')
        self.assertNotIn('set_user_saved_state_cpsr(saved_state, PSR64_USER64_DEFAULT);', status)
        self.assertIn('uint32_t piano_user_ssbs64 = 0;', status)
        commpage = self.read('osfmk/arm/commpage/commpage.c')
        self.assertIn('os_atomic_store(&piano_user_ssbs64, (uint32_t)PSR64_SSBS_64, relaxed);', commpage)
        self.assertIn('SYSCTL_PROC(_machdep, OID_AUTO, piano_user_ssbs', self.read('bsd/dev/arm64/sysctl.c'))

    def test_shareability(self):
        reg = self.read('osfmk/arm64/proc_reg.h')
        self.assertRegex(reg, r'#define SH_OUTER_MEMORY 0x3\b')
        self.assertNotIn('TCR_SH0_OUTER | TCR_ORGN0_WRITEBACK', reg)
        self.assertNotIn('TCR_SH1_OUTER | TCR_ORGN1_WRITEBACK', reg)

    def test_global_shared_region(self):
        board = self.read('pexpert/pexpert/arm64/BCM2837.h')
        self.assertNotRegex(board, r'#if XNU_VM_GUEST_TLB\s*\n#define HAS_16BIT_ASID')
        self.assertRegex(board, r'\n#define HAS_16BIT_ASID 1\n')
        self.assertIn('#if XNU_VM_GUEST_TLB', self.read('osfmk/arm/pmap/pmap.c'))
        cpu = self.read('osfmk/arm64/cpu.c')
        start = cpu.index('virt_idle_stats_period != 0;')
        wfi = cpu[start:cpu.index('virt_wfi_ticks, mach_absolute_time()', start) + 64]
        for counter in ('virt_wfi_entries', 'virt_idle_entries', 'virt_idle_exit[3]', 'virt_wfi_ticks'):
            self.assertRegex(wfi, r'if \(idle_stats\) \{[^}]*' + re.escape(counter))

    def test_config(self):
        master = self.read('config/MASTER.arm64.bcm2837')
        dev = {m.group(1): m.group(2) for m in re.finditer(r'^#  (\w+_DEV) =\s*\[(.*)\]', master, re.M)}
        for name, gone in (('IOKIT_DEV', 'iokitstats'), ('IOKIT_DEV', 'iotracking'), ('LIBKERN_DEV', 'iotracking'),
                           ('PERF_DBG_DEV', 'config_memory_microstackshot'), ('MACH_DEV', 'importance_trace'),
                           ('KERNEL_DEV', 'proc_ref_debug')):
            self.assertNotIn(gone, dev[name].split(), name)
        self.assertIn('config_skip_precise_user_kernel_time', dev['MACH_DEV'].split())
        zalloc = self.read('osfmk/kern/zalloc.c')
        call = zalloc.index('zone_leaks_scan(array, count')
        self.assertEqual(zalloc.rfind('#if IOTRACKING', 0, call), zalloc.rfind('#if', 0, call))


if __name__ == '__main__':
    unittest.main()
