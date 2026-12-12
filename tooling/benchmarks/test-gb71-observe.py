#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the macOS observer with a local synthetic workload."""
import csv
import ctypes
import pathlib
import subprocess
import sys
import tempfile
import unittest

SOURCE = pathlib.Path(__file__).with_name("gb71-observe.c")
WORK = """
import sys, time
for line in ['Single-Core', '  Running One', '  Running Two', 'Multi-Core',
             '  Running One', 'Uploading results', 'Benchmark Summary']:
    print(line, flush=True)
    time.sleep(.05)
sys.exit(23)
"""

# The host has no Piano sysctls. Alternate the control at each marker and
# fail if the observer fetches a snapshot while counting is disabled.
CENSUS_FIXTURE = r"""
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
static int fixture_sysctl(const char *name, void *out, size_t *size, void *in, size_t len)
{
    static int enabled;
    if (!strcmp(name, "machdep.piano_vmfault_census")) {
        enabled ^= 1;
        if (*size < sizeof(enabled)) abort();
        *size = sizeof(enabled);
        memcpy(out, &enabled, *size);
        return 0;
    }
    if (!strcmp(name, "machdep.piano_vmfault_census_stats")) {
        const char rows[] = "enabled=1\ncpu=0 enter=17\ncpu=1 enter=42";
        if (!enabled || *size < sizeof(rows)) abort();
        *size = sizeof(rows);
        memcpy(out, rows, *size);
        return 0;
    }
    return sysctlbyname(name, out, size, in, len);
}
#define sysctlbyname fixture_sysctl
"""


class Observer(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.trace = pathlib.Path(tmp.name, 'trace.tsv')
        self.binary = pathlib.Path(tmp.name, 'observe')
        flags = ['-O2', '-Wall', '-Wextra', '-Werror', '-std=c11']
        if self._testMethodName.endswith('sanitized'):
            flags += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        if self._testMethodName.startswith('test_census'):
            header = self.trace.with_suffix('.h')
            header.write_text(CENSUS_FIXTURE)
            flags += ['-include', header]
        subprocess.run(['clang', *flags, SOURCE, '-o', self.binary], check=True)

    def exercise(self):
        result = subprocess.run([self.binary, self.trace, sys.executable, '-c', WORK],
                                capture_output=True)
        self.assertEqual(result.returncode, 23, result.stderr)
        self.assertEqual(result.stdout, b'Single-Core\n  Running One\n  Running Two\nMulti-Core\n'
                                        b'  Running One\nUploading results\nBenchmark Summary\n')
        self.assertEqual(result.stderr, b'')
        lines = self.trace.read_text().splitlines()
        self.assertTrue(any(s.startswith('# hw.pagesize=') for s in lines))
        self.assertTrue(any(s.startswith('# machdep.piano_oryon_prime_pull=') for s in lines))
        caps = getattr(ctypes.CDLL(None), '_get_cpu_capabilities', None)
        expected = 'NA'
        if caps:
            caps.restype = ctypes.c_uint64
            expected = f'0x{caps():016x}'
        self.assertIn('# commpage_cpu_capabilities64=' + expected, lines)
        for name in ('AdvSIMD', 'AdvSIMD_HPFPCvt', 'arm.AdvSIMD', 'arm.AdvSIMD_HPFPCvt',
                     'armv8_crc32', 'arm.FEAT_BF16'):
            self.assertTrue(any(s.startswith(f'# hw.optional.{name}=') for s in lines))
        rows = list(csv.DictReader((s for s in lines if not s.startswith('#')), delimiter='\t'))
        self.assertEqual([(r['phase'], r['marker']) for r in rows],
                         [('startup', 'start'), ('SC', 'One'), ('SC', 'Two'), ('MC', 'One'), ('MC', 'end')])
        for row in rows[1:]:
            self.assertNotIn(None, row)
            self.assertIsNotNone(row['gpu_idle_votes'])
            self.assertTrue(row['prime_stats'] == 'NA' or row['prime_stats'].startswith('stats='))
            self.assertIn(row['vmfault_census'], ('0', '1', 'NA'))
            if row['vmfault_census'] != '1':
                self.assertEqual(row['vmfault_stats'], 'NA')
            else:
                self.assertIn('enter=', row['vmfault_stats'])
            self.assertGreater(int(row['threads']), 0)
            self.assertGreaterEqual(int(row['faults']), 0)
            for key in ('system_faults', 'system_zero_fill_pages'):
                if row[key] != 'NA':
                    self.assertGreater(int(row[key]), 0)
            self.assertIn('0:', row['system_cpu_user_system_nice_ticks'])
        self.assertGreater(int(rows[-1]['uptime_ns']), int(rows[1]['uptime_ns']))
        return rows

    def test_census_sanitized(self):
        for index, row in enumerate(self.exercise()):
            self.assertEqual(row['vmfault_census'], str(1 - index % 2))
            self.assertEqual(row['vmfault_stats'], 'NA' if index % 2 else
                             'enabled=1 cpu=0 enter=17 cpu=1 enter=42')

    def test_release(self):
        self.exercise()

    def test_sanitized(self):
        self.exercise()

    def test_existing_trace(self):
        self.trace.write_text('keep')
        run = subprocess.run([self.binary, self.trace, '/usr/bin/true'], capture_output=True)
        self.assertNotEqual(run.returncode, 0)
        self.assertEqual(self.trace.read_text(), 'keep')

    def test_missing_child(self):
        run = subprocess.run([self.binary, self.trace, self.trace.parent / 'absent'], capture_output=True)
        self.assertNotEqual(run.returncode, 0)
        self.assertIn(b'spawn:', run.stderr)


if __name__ == '__main__':
    unittest.main()
