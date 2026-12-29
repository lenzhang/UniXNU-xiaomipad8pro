#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit test of the persistent disk cache (anecache.c): atomic store-then-rename, warm load, corrupt and truncated
entries, version and digest mismatch, stale version folder eviction, and the size bound's oldest-use eviction.
ASan + UBSan."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

import hostbuild


class Cache(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = str(Path(cls.tmp.name) / "anecache_cases")
        hostbuild.build(cls.exe, ("anecache.c", "tests/anecache_cases.c"))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_cache_cases(self):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([self.exe, d], capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("anecache_cases: ok", r.stdout)
            self.assertNotIn("Sanitizer", r.stderr)


if __name__ == "__main__":
    unittest.main()
