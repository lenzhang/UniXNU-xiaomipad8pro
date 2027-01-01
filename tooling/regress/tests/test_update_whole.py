#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026-2027, Leo Zhang. All rights reserved.
"""update-whole.sh on a scratch root: an update that arrived, and tablet 1 on 2027-01-02, kernel and programs of two versions (W-586)."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parent.parent / 'update-whole.sh'
FAT = '''#!/bin/sh
case $1 in get) cp "$2/$3" "$4" ;; exists) [ -e "$2/$3" ] ;; info) echo '{"cluster_bytes": 4096, "free_bytes": 104857600}' ;; esac
'''


def sha(data):
    return hashlib.sha256(data).hexdigest()


class UpdateRow(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        for name, text in {'bin/sysctl': '#!/bin/sh\necho "x=1 piano-version=1.3.8-a"\n', 'bin/fat': FAT, 'usr/local/bin/tool': 'A'}.items():
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
            path.chmod(0o755)
        self.stage = self.root / 'private/var/piano/userland'
        self.stage.mkdir(parents=True)
        (self.stage / 'manifest.tsv').write_text(f'# unit\ntool\tfile\t1\t0755\troot\twheel\t{sha(b"A")}\tfiles/tool/tool\t/usr/local/bin/tool\t-\n')
        (self.stage / 'SHA256SUMS').write_text('A')
        self.update = self.root / 'esp/EFI/UniXNU/Update'
        self.update.mkdir(parents=True)
        self.state('')

    def state(self, text):
        (self.update / 'state.json').write_text(json.dumps({'default': {'version': '1.3.8-a', 'stage': sha(b'A')}, 'result': {'text': text}}))

    def rows(self):
        r = subprocess.run(['/bin/bash', SCRIPT, 'here'], capture_output=True, text=True, timeout=60, env={
            **os.environ, 'PATH': f"{self.root / 'bin'}:{os.environ['PATH']}", 'PIANO_USERLAND_ROOT': str(self.root),
            'PIANO_ESP_FAT': str(self.root / 'bin/fat'), 'PIANO_ESP_DEVICE': str(self.root / 'esp')})
        return r.returncode, [line.split()[1:3] for line in r.stdout.splitlines() if line.startswith('ROW')], r.stdout + r.stderr

    def test_whole(self):
        code, rows, said = self.rows()
        self.assertEqual((code, rows), (0, [['PASS', f'{name}:'] for name in ('kernel', 'stage', 'files', 'status', 'boot-partition')]), said)
        self.assertIn('100 MiB free', said)

    def test_two_versions(self):
        (self.stage / 'SHA256SUMS').write_text('B')
        (self.root / 'usr/local/bin/tool').write_text('B')
        self.state('the programs of 1.3.8-a could not be installed')
        (self.update / '1.3.8-a').mkdir()
        code, rows, said = self.rows()
        self.assertEqual((code, rows), (1, [['PASS', 'kernel:']] + [['FAIL', f'{name}:'] for name in ('stage', 'files', 'status', 'boot-partition')]),
                         said)


if __name__ == '__main__':
    unittest.main()
