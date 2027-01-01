#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""AMFI's dyld answer with launchd's shared cache directory (k27-full-volume 0002): the patch's own lines, on the host."""
import os
import re
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SERIES = ROOT / 'patches/k27-full-volume'
PATCH = next(SERIES.glob('0002-*.patch')).read_text()
HOST = r'''
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define XNU_OWNER_CACHE_MOUNT 1
typedef struct proc { int pid; } *proc_t;
typedef uint64_t user_addr_t;
struct args { int call; user_addr_t arg; };
int native_owner_cache_in_environment;
static int copies, bad_copy;    /* the copy that fails, from 1 */
static int proc_getpid(proc_t p) { return p->pid; }
static int copyin(user_addr_t from, void *to, size_t n) { if (++copies == bad_copy) return EFAULT; memcpy(to, (void *)from, n); return 0; }
static int copyout(const void *from, user_addr_t to, size_t n) { if (++copies == bad_copy) return EFAULT; memcpy((void *)to, from, n); return 0; }
#define printf(...) ((void)0)
BLOCK
static int
mac_syscall(proc_t p, const char *target, struct args *uap, int error)
{
CALL
	return error;
}
#undef printf
static int failures;
static void
check(const char *what, int pid, int ours, const char *policy, int call, int error, int bad, uint64_t answer, int want, uint64_t left)
{
	struct proc p = { pid };
	uint64_t guard[3] = { ~0ULL, answer, ~0ULL }, request[2] = { 0x1234, (uint64_t)&guard[1] };
	struct args uap = { call, (user_addr_t)request };
	native_owner_cache_in_environment = ours; copies = 0; bad_copy = bad;
	int got = mac_syscall(&p, policy, &uap, error);
	if (got != want || guard[1] != left || guard[0] != ~0ULL || guard[2] != ~0ULL || request[0] != 0x1234) {
		printf("%s: error %d (want %d), answer %#llx (want %#llx)\n", what, got, want, guard[1], left); failures++;
	}
}
int
main(void)
{
	check("launchd, AMFI says none", 1, 1, "AMFI", 0x5a, 0, 0, 0, 0, 4);
	check("launchd, AMFI's own flags stay", 1, 1, "AMFI", 0x5a, 0, 0, 0x60, 0, 0x64);
	check("launchd, already allowed", 1, 1, "AMFI", 0x5a, 0, 0, 0x16, 0, 0x16);
	check("another process", 2, 1, "AMFI", 0x5a, 0, 0, 0, 0, 0);
	check("the directory is not from the kernel", 1, 0, "AMFI", 0x5a, 0, 0, 0, 0, 0);
	check("another AMFI call", 1, 1, "AMFI", 0x5b, 0, 0, 0, 0, 0);
	check("another policy", 1, 1, "Sandbox", 0x5a, 0, 0, 0, 0, 0);
	check("AMFI failed", 1, 1, "AMFI", 0x5a, EPERM, 0, 0, EPERM, 0);
	check("request unreadable", 1, 1, "AMFI", 0x5a, 0, 1, 0, EFAULT, 0);
	check("answer unreadable", 1, 1, "AMFI", 0x5a, 0, 2, 0, EFAULT, 0);
	check("answer unwritable", 1, 1, "AMFI", 0x5a, 0, 3, 0, EFAULT, 0);
	return failures != 0;
}
'''
MUTANTS = (
    ('proc_getpid(p) != 1 || ', ''),
    ('!native_owner_cache_in_environment ||', ''),
    ('call != AMFI_CHECK_DYLD_POLICY_SELF || ', ''),
    (' || strcmp(policy, "AMFI") != 0', ''),
    ('answer |= ', 'answer = '),
    ('CACHE      0x4ULL', 'CACHE      0x2ULL'),
    ('if (error == 0) {', 'if (1) {'),
    ('(user_addr_t)request[1], sizeof(answer));', '(user_addr_t)request[0], sizeof(answer));'),
    ('return copyout(', 'return 0 * copyout('),
)


def parts(text):
    """The helper, and its call in __mac_syscall(), as the patch adds them."""
    added = [line[1:] for line in text[text.index('+++ b/security/mac_base.c'):].splitlines()[1:] if line.startswith('+')]
    source = '\n'.join(added) + '\n'
    call = source.rindex('#if defined(XNU_OWNER_CACHE_MOUNT)')
    block = source[source.index('#define AMFI_CHECK'):call]
    return block[:block.index('#endif')], source[call:]


def failed(text, work):
    block, call = parts(text)
    work.mkdir()
    (work / 'host.c').write_text(HOST.replace('BLOCK', block).replace('CALL', call))
    built = subprocess.run(['clang', '-std=gnu11', '-O1', '-Wall', '-Wno-unused-variable', '-fsanitize=address,undefined',
                            '-fno-sanitize-recover=all', 'host.c', '-o', 'host'], cwd=work, capture_output=True, text=True)
    if built.returncode:
        raise AssertionError(built.stderr[:3000])
    ran = subprocess.run([work / 'host'], capture_output=True, text=True)
    return ran.returncode, ran.stdout + ran.stderr[:600]


class LaunchdCacheDirectory(unittest.TestCase):
    def test_only_launchd_gets_only_the_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            code, output = failed(PATCH, Path(tmp) / 'real')
            self.assertEqual(code, 0, output)

    def test_mutants_fail(self):
        def run(item):
            index, (old, new) = item
            self.assertEqual(PATCH.count(old), 1, old)
            return failed(PATCH.replace(old, new), Path(tmp) / f'm{index}')[0]
        with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(min(5, os.cpu_count())) as pool:
            alive = [MUTANTS[i][0] for i, code in enumerate(pool.map(run, enumerate(MUTANTS))) if code == 0]
        self.assertEqual(alive, [])

    def test_flag_follows_the_environment(self):
        """The flag is set where launchd's environment is replaced, after the copies that can fail, and nowhere else."""
        hunk = PATCH[PATCH.index('+++ b/bsd/kern/kern_exec.c'):PATCH.index('diff --git a/security')]
        self.assertRegex(hunk, r'goto done;\n \t\t\*envp = scratch \+ 0xd00;\n\+\t\tnative_owner_cache_in_environment = 1;\n')
        self.assertEqual(len(re.findall(r'^\+.*native_owner_cache_in_environment = [^0]', PATCH, re.M)), 1)
        self.assertIn('DYLD_SHARED_CACHE_DIR=', next(SERIES.glob('0001-*.patch')).read_text())


if __name__ == '__main__':
    unittest.main()
