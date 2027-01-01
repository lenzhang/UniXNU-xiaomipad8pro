#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026-2027, Leo Zhang. All rights reserved.
"""gpu-driver-whole.sh on a scratch root: the kit's driver, the whole one before, a mixture, and an image that is not in the view (W-563)."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parent.parent / 'gpu-driver-whole.sh'
FILES = [f'{part}/NativeAdrenoMetal6.bundle/Contents/MacOS/{name}' for part in ('addons', 'app-library/Frameworks')
         for name in ('NativeAdrenoMetal', 'libpiano_a830_compiler.dylib', 'libpiano_a830_direct.dylib')]


class DriverRow(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.folder('ngpu', 'new')
        rows = [f'gpu\tfile\ton\t0755\troot\twheel\t{hashlib.sha256(self.data(f, "new")).hexdigest()}\tfiles/x\t/private/var/ngpu/{f}\t-' for f in FILES]
        kit = self.root / 'private/var/piano/userland'
        kit.mkdir(parents=True)
        (kit / 'manifest.tsv').write_text('# unit\n' + '\n'.join(rows) + '\n')

    def data(self, file, version):
        return f'{file} {version}'.encode()

    def folder(self, name, version):
        for f in FILES:
            path = self.root / 'private/var' / name / f
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(self.data(f, version))

    def view(self, name):
        """What the kernel's mounts show: the files of this folder."""
        for part, place in (('addons', 'System/Library/Extensions'), ('app-library', 'System/Volumes/Preboot/Cryptexes/App/System/Library')):
            (self.root / place).parent.mkdir(parents=True, exist_ok=True)
            (self.root / place).symlink_to(self.root / 'private/var' / name / part)

    def check(self, loaded):
        files = [open(self.root / 'private/var' / loaded / f, 'rb') for f in FILES[3:]]
        try:
            return subprocess.run(['/bin/bash', SCRIPT, 'here'], capture_output=True, text=True, timeout=60,
                                  env={**os.environ, 'PIANO_USERLAND_ROOT': str(self.root), 'WINDOWSERVER_PID': str(os.getpid())})
        finally:
            for f in files:
                f.close()

    def test_the_kits_driver(self):
        self.view('ngpu')
        r = self.check('ngpu')
        self.assertEqual((r.returncode, r.stdout.count('ROW PASS')), (0, 3), r.stdout + r.stderr)

    def test_the_whole_driver_before_waits_for_the_restart(self):
        self.folder('ngpu.shown', 'old')
        self.view('ngpu.shown')
        r = self.check('ngpu.shown')
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn('ROW WAIT view', r.stdout)
        self.assertIn('ROW PASS windowserver', r.stdout)

    def test_a_mixture_fails(self):
        self.view('ngpu')
        (self.root / 'private/var/ngpu' / FILES[4]).write_bytes(self.data(FILES[4], 'old'))
        r = self.check('ngpu')
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn('ROW FAIL view: a mixture: 5 of 6', r.stdout)

    def test_a_windowserver_with_replaced_files_fails(self):
        shutil.copytree(self.root / 'private/var/ngpu', self.root / 'private/var/earlier')
        self.view('ngpu')
        r = self.check('earlier')
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn('ROW FAIL windowserver', r.stdout)


if __name__ == '__main__':
    unittest.main()
