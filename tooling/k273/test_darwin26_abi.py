#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for Darwin 26 / macOS 27.3 syscall ABI patches.

yzddmr6/onepluspad-2pro-macos tests/kernel/test_darwin26_abi.py, with the kernel-darwin26-abi recipe of its tests/host-tests.toml, on
Piano's patch series. See patches/k273/NOTICE-full-abi-1227.md. test-fd-abi.py runs the patched kernel code itself.
"""
import importlib
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}


ROOT = Path(__file__).resolve().parents[2]
PATCH_ROOT = ROOT / 'patches/k273'
COMPLETION = '0005-bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch'
CHECK_NP_BOUNDS = '0006-vm-copyout-shared-region-bounds-on-check-np-enomem.patch'
sys.path.insert(0, str(ROOT / 'tooling/repro'))
inputs = importlib.import_module('k27-inputs')


class Darwin26AbiTests(unittest.TestCase):
    def test_series_order(self):
        for variant in inputs.VARIANTS:
            lines = [path.relative_to(ROOT / 'patches').as_posix()
                     for path in inputs.local_series('k273', variant, 66, standalone=True)]
            i0 = lines.index('k273/0001-darwin26-syscalls.patch')
            self.assertEqual(lines[i0 + 1], 'k273/0002-k273-pipe2-retval-abi.patch')
            self.assertEqual(lines[i0 + 2], 'k273/0003-k273-pipe2-clofork.patch')
            self.assertGreater(lines.index(f'k273/{COMPLETION}'), i0 + 2)
            self.assertEqual(lines.count(f'k273/{COMPLETION}'), 1)
            self.assertGreater(lines.index(f'k273/{CHECK_NP_BOUNDS}'), lines.index(f'k273/{COMPLETION}'))
            self.assertEqual(lines.count(f'k273/{CHECK_NP_BOUNDS}'), 1)

    def test_check_np_enomem_bounds_patch(self):
        patch = (PATCH_ROOT / CHECK_NP_BOUNDS).read_text()
        self.assertIn('+vm_shared_region_get_bounds(', patch)
        self.assertIn('+			} else if (error == ENOMEM && task_get_64bit_addr(task)) {', patch)
        self.assertIn('+				uint64_t packed = ((uint64_t)sr_base << 17) |', patch)
        self.assertIn('+				    (((uint64_t)sr_size >> 30) & UINT64_C(0x1ffff));', patch)
        base, size = 0x180000000, 0x100000000
        packed = ((base << 17) | ((size >> 30) & 0x1ffff)) & 0xffffffffffffffff
        self.assertEqual(packed >> 17, base)
        self.assertEqual((packed & 0x1ffff) << 30, size)

    def test_setfd_clofork_helper(self):
        with TemporaryDirectory(prefix='piano-fd-clofork-') as out:
            subprocess.run(['git', '-C', out, '--git-dir=/dev/null', 'apply', '--include=bsd/kern/k27_fd_clofork.h',
                            PATCH_ROOT / COMPLETION], check=True, env=GIT_ENV)
            subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', f'-I{out}/bsd/kern',
                            ROOT / 'tooling/k273/fd-abi/test_fd_clofork.c', '-o', f'{out}/t'], check=True)
            subprocess.run([f'{out}/t'], check=True)

    def test_pipe2_returns_via_retval(self):
        patch = (PATCH_ROOT / '0002-k273-pipe2-retval-abi.patch').read_text()
        self.assertIn('+pipe2(proc_t p, struct pipe2_args *uap, int32_t *retval)', patch)
        self.assertIn('+\treturn pipe_common(p, uap->flags, retval);', patch)
        self.assertIn('-\terror = copyout(fds, uap->fildes, sizeof(fds));', patch)

    def test_fcntl_getfd_reports_clofork(self):
        patch = (PATCH_ROOT / '0003-k273-pipe2-clofork.patch').read_text()
        self.assertIn('((fp->fp_flags & FP_CLOFORK) ? FD_CLOFORK : 0);', patch)

    def test_local_abi_completion_patch(self):
        patch = (PATCH_ROOT / COMPLETION).read_text()
        self.assertIn('+#define F_DUPFD_CLOFORK         115', patch)
        self.assertIn('+\tcase F_DUPFD_CLOFORK:', patch)
        self.assertIn('+\t\t    (cmd == F_DUPFD_CLOFORK ? FP_CLOFORK : 0), retval);', patch)
        self.assertIn('+#include "k27_fd_clofork.h"', patch)
        self.assertIn('+\t\tfp->fp_flags = (fileproc_flags_t)k27_fd_apply_setfd_clofork(', patch)
        self.assertIn('+	if (guard_attrs != 0) {', patch)
        self.assertIn('+	case DTYPE_KQUEUE:', patch)
        self.assertIn('+	case DTYPE_NETPOLICY:', patch)
        self.assertIn('+	case DTYPE_CHANNEL:', patch)
        self.assertIn('+	case DTYPE_NEXUS:', patch)
        self.assertNotIn('!(fp->fp_guard_attrs & GUARD_CLOSE)', patch)
        self.assertIn('+	if (uap->flag & ~(AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH)) {', patch)
        self.assertIn('-	if (uap->flag & AT_UNIQUE) {', patch)
        self.assertIn('+	if (options & FSOPT_RESOLVE_BENEATH) {', patch)
        self.assertIn('+		nd.ni_flag |= NAMEI_RESOLVE_BENEATH;', patch)


if __name__ == '__main__':
    unittest.main()
