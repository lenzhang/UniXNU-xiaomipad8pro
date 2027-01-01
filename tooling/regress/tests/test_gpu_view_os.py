#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2027 Leo Zhang.
"""gpu-view-os.sh on a scratch root: the new place, the old kernel as the control, and a compiler that is not beside the driver (W-581)."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parent.parent / 'gpu-view-os.sh'
BUNDLE = 'NativeAdrenoMetal6.bundle'
FRAMEWORKS = 'System/Volumes/Preboot/Cryptexes/{}/System/Library/Frameworks/' + BUNDLE
PARTS = ('NativeAdrenoMetal', 'libpiano_a830_compiler.dylib', 'libpiano_a830_direct.dylib')


class ViewRow(unittest.TestCase):
    def tablet(self, place):
        """What programs see: the files in the cryptex PLACE, the other way a link to it, and the links in Extensions."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name).resolve()
        app, files, links = root / FRAMEWORKS.format('App'), root / FRAMEWORKS.format(place), root / 'System/Library/Extensions' / BUNDLE
        for folder in (files, links):
            (folder / 'Contents/MacOS').mkdir(parents=True)
        if place == 'OS':
            app.parent.mkdir(parents=True)
            app.symlink_to(files)
        for part in PARTS:
            (files / 'Contents/MacOS' / part).write_text(part)
            (links / 'Contents/MacOS' / part).symlink_to(app / 'Contents/MacOS' / part)
        return root, files / 'Contents/MacOS', links / 'Contents/MacOS'

    def rows(self, root):
        p = subprocess.run(['/bin/bash', SCRIPT, 'here'], capture_output=True, text=True, timeout=60,
                           env={**os.environ, 'PIANO_USERLAND_ROOT': str(root)})
        rows = {line.split()[2].rstrip(':'): line.split()[1] for line in p.stdout.splitlines() if line.startswith('ROW ')}
        self.assertEqual(rows.keys(), {'start', 'place', 'agree', 'programs', 'service', 'wechat'}, p.stdout + p.stderr)
        return p.returncode, [name for name, result in rows.items() if result == 'FAIL']

    def test_rows(self):
        root, files, links = self.tablet('OS')
        self.assertEqual(self.rows(root), (0, []))
        link = links / PARTS[1]
        link.unlink()
        link.write_text('another compiler')
        self.assertEqual(self.rows(root), (1, ['place', 'agree']))
        link.unlink()
        self.assertEqual(self.rows(root), (1, ['place', 'agree']), 'a link that leads nowhere')

    def test_control(self):
        self.assertEqual(self.rows(self.tablet('App')[0]), (1, ['place']))


if __name__ == '__main__':
    unittest.main()
