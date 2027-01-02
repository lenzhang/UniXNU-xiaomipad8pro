#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test k27 0240 to 0247 (the faults of stock XNU that the sister projects repaired, W-654) with the kernel's own code.

The functions the patches add or change are cut out of the patched tree and run on the host under ASan and UBSan:
pages that stop being cacheable (0240, upstream-0102/batch_uncache.c), files whose compressed header could not be read (0243,
decmpfs_looks.c), the end of the low battery condition (0244), libdispatch's question who holds a queue (0245,
workloop_question.c), the clusters of a CPU without SME (0247). The check of a program's signed pointer (0241) is compiled for
arm64e and must hold no instruction that can trap. 0246 is read from the sources. Each has a control: the same test must fail
with the line of before the patch. 0242 is in test-k27-user-pages.py.

    test-k27-upstream-0102.py [--xnu TREE] [unittest arguments]

TREE: a patched XNU source tree; by default the files needed are staged from the local mirror (k27_xnu_input.py).
"""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import k27_xnu_input  # noqa: E402

PMAP, HEADER, CLUSTERS = 'osfmk/arm/pmap/pmap.c', 'osfmk/arm/machine_routines.h', 'bsd/pthread/pthread_workqueue.c'
DECMPFS, EVENT, ROOT_DOMAIN = 'bsd/kern/decmpfs.c', 'bsd/kern/kern_event.c', 'iokit/Kernel/IOPMrootDomain.cpp'
SYSCTLS = ('bsd/kern/kern_sysctl.c', 'bsd/kern/sys_sched.c', 'bsd/vm/vm_unix.c')
NEEDED = [PMAP, HEADER, CLUSTERS, DECMPFS, EVENT, ROOT_DOMAIN, *SYSCTLS]

# Sysctls of the kernel's own tests that every program could write: they lock another program's memory for good, cap the swap,
# park a thread for ever, raise a guard exception or turn a panic off.
TEST_SWITCHES = ('dbg_vm_entry_lock_block', 'dbg_vm_entry_read_count', 'dbg_range_lock_wakeup', 'num_swap_files_configured',
                 'task_no_footprint_for_debug', 'unwedge_thread', 'wedge_thread', 'turnstiles_test_lock', 'turnstiles_test_unlock',
                 'file_perm_guard_exception', 'thread_block_hint', 'sched_task_set_no_smt', 'sched_thread_set_no_smt',
                 'panic_object_not_alive', 'fbdp_no_panic', 'footprint_suspend', 'footprint_suspend_allowed')


def once(text, old, new):
    """The text with `old`, which it holds exactly once, replaced: a control's line of before the patch."""
    if text.count(old) != 1:
        raise ValueError(f'{text.count(old)} times in the source: {old!r}')
    return text.replace(old, new)


def between(text, start, end):
    if text.count(start) != 1:
        raise ValueError(f'{text.count(start)} times in the source: {start!r}')
    text = text[text.index(start):]
    return text[:text.index(end)]


def debug_only(text, name):
    """Whether every registration of the sysctl stands under an #if that holds only for DEBUG kernels."""
    stack, found = [], []
    for line in text.splitlines():
        if re.match(r'\s*#\s*if', line):
            stack.append(line.split('/*')[0])
        elif re.match(r'\s*#\s*(else|elif)', line):
            stack[-1] = line
        elif re.match(r'\s*#\s*endif', line):
            stack.pop()
        elif re.match(r'SYSCTL_\w+\(\w+, OID_AUTO, ' + name + ',', line):
            found.append(any(re.search(r'(?:#\s*if|&&)\s+DEBUG\s*$', c) for c in stack))
    return found


class Upstream(unittest.TestCase):
    xnu = None

    def source(self, path):
        return (self.xnu / path).read_text()

    def function(self, path, name):
        """A function's definition, from its return type to the closing brace."""
        found = re.findall(r'^[^\n#/{};]*\n' + name + r'\((?:[^;{]|#if.*\n)*?\)\n\{\n.*?^\}\n', self.source(path), re.M | re.S)
        self.assertEqual(len(found), 1, f'{name} in {path}')
        return found[0]

    def run_c(self, test, headers=None):
        """True when the test passes; a compiler error is an error of the test itself. test: a file here, or the program's text."""
        with tempfile.TemporaryDirectory(prefix='upstream-0102-') as scratch:
            for name, text in (headers or {}).items():
                (Path(scratch) / name).write_text(text)
            path = HERE / 'upstream-0102' / test
            if '\n' in test:
                path = Path(scratch) / 'test.c'
                path.write_text(test)
            binary = Path(scratch) / 'test'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                            '-Wno-unused-parameter', '-Wno-unknown-warning-option', '-Wno-tautological-overlap-compare',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', f'-I{scratch}', path, '-o', binary], check=True)
            return subprocess.run([binary], capture_output=True).returncode == 0

    def test_pages_that_stop_being_cacheable(self):
        source = self.source(PMAP)
        state = re.search(r'^typedef struct \{[^}]*\} batch_set_cache_attr_state_t;\n', source, re.M)[0]
        size = re.search(r'^#define PMAP_BATCH_SYNC_PAGES .*\n', source, re.M)[0]
        test, run, array = (self.function(PMAP, 'pmap_' + name) for name in
                            ('wimg_needs_sync', 'batch_set_cache_attributes_internal', 'batch_set_cache_attributes_array'))
        run = once(run, '__asm__ volatile ("dc civac, %0" :: "r"(line) : "memory");', 'civac(line);')
        passes = lambda run=run, size=size: self.run_c('batch_uncache.c', {'batch.h': state + size + test + run + array})
        self.assertTrue(passes())
        self.assertFalse(passes(once(run, 'pmap_wimg_needs_sync(wimg_bits_prev, wimg_bits_new) ||', 'false ||')))
        self.assertFalse(passes(size=size.replace('64', '4096')))

    def test_lists_of_pages_take_the_same_way(self):
        whole = self.function(PMAP, 'pmap_batch_set_cache_attributes')
        self.assertEqual(whole.count('pmap_batch_set_cache_attributes_array('), 3)
        self.assertNotIn('pmap_set_cache_attributes_internal(', whole)
        self.assertIn('if (pmap_wimg_needs_sync(wimg_bits_prev, wimg_bits_new)) {', self.function(PMAP, 'pmap_sync_wimg'))

    def test_a_programs_signed_pointer(self):
        clang = os.environ.get('CLANG') or shutil.which('clang')
        if not clang:
            self.skipTest('needs clang')
        header = self.source(HEADER)
        text = ('#include <stdint.h>\n#include <ptrauth.h>\n#define BCM2837 1\n#define OS_ALWAYS_INLINE __attribute__((always_inline))\n'
                '#define __probable(x) __builtin_expect(!!(x), 1)\nvoid *ml_poison_ptr(void *ptr, ptrauth_key key);\n'
                '#if __ARM_ARCH_8_6__ || ' + between(header, 'APPLEVIRTUALPLATFORM || defined(BCM2837)\n/*', '/**\n * Authenticates a signed') +
                between(header, 'static inline OS_ALWAYS_INLINE void *\nml_auth_ptr_unchecked(', '#endif') +
                'void *check(void *p, uint64_t d) { return ml_auth_ptr_unchecked(p, ptrauth_key_asia, d); }\n'
                'void *check_data(void *p, uint64_t d) { return ml_auth_ptr_unchecked(p, ptrauth_key_asdb, d); }\n')

        def traps(text):
            out = subprocess.run([clang, '--target=arm64e-apple-ios26.0', '-march=armv8.5a', '-ffreestanding', '-O2', '-xc', '-S', '-o', '-',
                                  '-'], input=text, check=True, capture_output=True, text=True).stdout
            self.assertRegex(out, r'\bpacia\b|\bautia\b')
            return bool(re.search(r'^\s+aut(ia|ib|da|db)\b', out, re.M))
        self.assertFalse(traps(text))
        self.assertTrue(traps(once(text, 'APPLEVIRTUALPLATFORM || defined(BCM2837)\n/*', 'APPLEVIRTUALPLATFORM\n/*')))

    def test_a_compressed_file_that_could_not_be_read(self):
        source = self.source(DECMPFS)
        parts = between(source, '#define DECMPFS_LOOKS 4', 'static int\ndecmpfs_fast_get_state(') + self.function(
            DECMPFS, 'decmpfs_file_is_compressed')
        passes = lambda text: self.run_c('decmpfs_looks.c', {'decmpfs.h': text})
        self.assertTrue(passes(parts))
        self.assertFalse(passes(once(parts, '} else if (!unsure) {', '} else if (!unsure || cp) {')))
        self.assertFalse(passes(once(parts, '#define DECMPFS_LOOKS 4 ', '#define DECMPFS_LOOKS 1 ')))
        self.assertIn('if (err && (err != ERANGE || hdr == NULL)) {', self.function(DECMPFS, 'decmpfs_fetch_compressed_header'))

    def test_a_charger_ends_the_low_battery_condition(self):
        part = between(self.source(ROOT_DOMAIN), 'acAdaptorConnected = (0 != (msg & kIOPMSetValue));', '// Tell CPU PM')
        program = ('#include <stdbool.h>\nenum { kIOPMSetValue = 1, kIOPMSetACAdaptorConnected = 2 };\n'
                   'static bool after(unsigned msg, bool lowBatteryCondition) { bool acAdaptorConnected;\n%s\n'
                   '(void)acAdaptorConnected; return lowBatteryCondition; }\n'
                   'int main(void) { return after(3, true) || after(3, false) || !after(2, true) || after(2, false); }\n')
        self.assertTrue(self.run_c(program % part))
        self.assertFalse(self.run_c(program % once(part, 'lowBatteryCondition = false;', '')))

    def test_a_charger_overtakes_the_emergency_sleep(self):
        # 0188's check as the drivers go down: a withdrawn request ends the sleep that the battery asked for, and no other
        part = between(self.source(ROOT_DOMAIN), '/* Recovery can precede this window while', 'if (!clamshellClosed) {')
        program = ('#include <stdbool.h>\nenum { kIOPMSleepReasonClamshell = 1, kIOPMSleepReasonLowPower = 5,\n'
                   '       kPianoReserveReady = 0, kPianoReserveRequested, kPianoReserveEntering };\n'
                   'static int cancelled, gPianoReserve;\n'
                   '#define piano_s2idle_cancel(who, why) (++cancelled)\n'
                   '#define OSCompareAndSwap(a, b, p) (*(p) == (a) ? (*(p) = (b), true) : false)\n'
                   'static int entry(int state, bool lowBatteryCondition, int lastSleepReason) { const bool thermalEmergencyState = false;\n'
                   ' cancelled = 0; gPianoReserve = state;\n%s\n return cancelled; }\n'
                   'int main(void) { return entry(kPianoReserveReady, true, 5) != 1 || entry(kPianoReserveReady, false, 5) != 1 ||\n'
                   ' entry(kPianoReserveRequested, false, 5) || gPianoReserve != kPianoReserveEntering ||\n'
                   ' entry(kPianoReserveRequested, true, 5) || entry(kPianoReserveReady, false, 1); }\n')
        self.assertTrue(self.run_c(program % part))
        self.assertFalse(self.run_c(program % once(part, '(lowBatteryCondition || lastSleepReason == kIOPMSleepReasonLowPower)',
                                                   'lowBatteryCondition')))

    def test_who_holds_a_queue(self):
        source = self.source(EVENT)
        look = between(source, '#define NOTE_WL_DISCOVER_ONLY', 'static inline void\nfilt_wllock(')
        attach, touch = self.function(EVENT, 'filt_wlattach'), self.function(EVENT, 'filt_wltouch')
        passes = lambda *parts: self.run_c('workloop_question.c', {'workloop.h': '\n'.join(parts)})
        self.assertTrue(passes(look, attach, touch))
        self.assertFalse(passes(look, once(attach, 'if (filt_wlonly_look(kev)) {', 'if (0) {'), touch))
        self.assertFalse(passes(look, attach, once(touch, 'if (filt_wlonly_look(kev)) {', 'if (0) {')))
        # no thread is noted as an owner that does not know of it
        self.assertNotIn('TENTATIVE', source)
        self.assertNotIn('DISCOVER_ONLY', self.function(EVENT, 'filt_wlupdate'))

    def test_switches_of_the_kernels_own_tests(self):
        text = '\n'.join(self.source(path) for path in SYSCTLS)
        for name in TEST_SWITCHES:
            with self.subTest(name):
                self.assertEqual(debug_only(text, name), [True])
        self.assertEqual(debug_only('#if DEVELOPMENT || DEBUG\nSYSCTL_PROC(_vm, OID_AUTO, x,\n#endif\n', 'x'), [False])
        # footprint(1) writes this one
        self.assertEqual(debug_only(text, 'region_footprint'), [False])

    def test_clusters_of_a_cpu_without_sme(self):
        function = self.function(CLUSTERS, 'bsdthread_get_max_parallelism')
        function = re.sub(r'\tstatic_assert\([^;]*;\n', '', function)
        program = ('#include <errno.h>\n#include <assert.h>\n'
                   'enum { QOS_PARALLELISM_COUNT_LOGICAL = 1, QOS_PARALLELISM_REALTIME = 2, QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE = 4,\n'
                   '       THREAD_QOS_UNSPECIFIED = 0, THREAD_QOS_LAST = 7 };\ntypedef unsigned thread_qos_t;\n'
                   'static int qos_max_parallelism(thread_qos_t q, unsigned long f) { (void)q; return f & 4 ? 2 : 8; }\n%s\n'
                   'int main(void) { int n = 0; assert(bsdthread_get_max_parallelism(4, 4, &n) == 0 && n == 2);\n'
                   ' assert(bsdthread_get_max_parallelism(4, 1, &n) == 0 && n == 8 && bsdthread_get_max_parallelism(4, 8, &n) == EINVAL);\n'
                   ' assert(bsdthread_get_max_parallelism(0, 4, &n) == EINVAL); return 0; }\n')
        self.assertTrue(self.run_c(program % function))
        refusal = 'if (flags & QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) { return ENOTSUP; }\n\tif (flags & QOS_PARALLELISM_REALTIME) {'
        self.assertFalse(self.run_c(program % once(function, 'if (flags & QOS_PARALLELISM_REALTIME) {', refusal)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--xnu', type=Path)
    args, remaining = parser.parse_known_args()
    with tempfile.TemporaryDirectory(prefix='upstream-0102-xnu-') as temporary:
        Upstream.xnu = k27_xnu_input.resolve_xnu(args.xnu, NEEDED, temporary)
        if Upstream.xnu is None:
            print('SKIP: no patched XNU tree and no local mirror to stage one from')
            sys.exit(0)
        unittest.main(argv=[__file__, *remaining])
