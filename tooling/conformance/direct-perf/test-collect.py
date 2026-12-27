#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""collect.zsh with stand-ins for sysctl and ps: what it writes is what the importer reads, and a source that fails stays a failure."""
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import join
from sources import load

HERE = Path(__file__).resolve().parent
SYSCTL = r'''#!/bin/sh
for name; do :; done
case $name in
*busy) n=$(cat "$0.n" 2>/dev/null || echo 0); echo $((n + 1)) > "$0.n"; echo "busy_us $((1000 + n * 5000)) low_busy_us 0 submits $n bursts 1" ;;
*state) echo "$name of two
lines" ;;
*) echo "unknown oid '$name'" >&2; exit 1 ;;
esac
'''


@unittest.skipUnless(shutil.which('zsh'), 'no zsh')
class Collect(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        text = (HERE / 'collect.zsh').read_text()
        for path, body in (('/usr/sbin/sysctl', SYSCTL), ('/bin/ps', '#!/bin/sh\necho "  300 1 0:01.00 9 /x/WindowServer"\n')):
            stand_in = self.dir / Path(path).name
            stand_in.write_text(body)
            stand_in.chmod(0o755)
            self.assertIn(path, text)
            text = text.replace(path, str(stand_in))
        (self.dir / 'collect.zsh').write_text(text)

    def run_it(self, *args):
        return subprocess.run(['zsh', '-f', str(self.dir / 'collect.zsh'), *map(str, args)], capture_output=True, text=True, timeout=60)

    def test_capture(self):
        out = self.dir / 'c.txt'
        r = self.run_it(out, 'scroll', 1)
        self.assertEqual((r.returncode, r.stderr), (0, ''))
        c = load(out)
        self.assertEqual(c.scene, 'scroll')
        self.assertEqual(len(c.reads['machdep.piano_gpu_busy']), 2)             # at 0 and at 1 s
        gap = c.reads['machdep.piano_gpu_busy'][1].t0 - c.reads['machdep.piano_gpu_busy'][0].t0
        self.assertGreater(gap, 700_000)
        self.assertIn('two\nlines', c.reads['machdep.piano_gpu_state'][0].body)
        self.assertIsNone(c.reads['ps'][0].error)
        for name in ('ring', 'machdep.piano_gpu_frames'):
            self.assertIn('the read failed', c.reads[name][0].error)
        row = join.row(c)
        for part in ('display', 'gpu', 'service', 'pictures', 'cpu'):
            self.assertIn('withheld', row[part])
        self.assertEqual(self.run_it(out, 'scroll', 1).returncode, 2)           # it does not write over a capture

    def test_arguments(self):
        for bad in (['a'], ['Bad scene', 1], ['scroll', 0], ['scroll', 'x']):
            self.assertEqual(self.run_it(self.dir / 'n.txt', *bad).returncode, 2, bad)
            self.assertFalse((self.dir / 'n.txt').exists())

    def test_it_only_reads(self):
        """Nothing in it writes a setting, stops a process, takes a stack or reaches another machine."""
        code = re.sub(r'^\s*#.*$', '', (HERE / 'collect.zsh').read_text(), flags=re.M)
        self.assertNotRegex(code, r'sysctl\s+(-w|\S+=)|\b(kill|pkill|killall|sample|spindump|sysdiagnose|ktrace|pmset|nvram|ssh|adb|curl|sudo)\b')


if __name__ == '__main__':
    unittest.main()
