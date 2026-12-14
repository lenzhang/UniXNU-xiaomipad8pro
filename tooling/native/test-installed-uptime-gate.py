#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""installed-uptime-gate.sh against fake ssh answers: kern.boottime is parsed from '{ sec = N,' only (a greedy 'sec = N'
match took the usec field: every gate built on it passed at any uptime), the wait covers the gap to MIN_UPTIME_S, and no
answer means no wait."""
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

GATE = Path(__file__).with_name('installed-uptime-gate.sh')


def gate(answer, min_uptime=120):
    with tempfile.TemporaryDirectory() as directory:
        fake = Path(directory) / 'ssh'
        fake.write_text('#!/bin/bash\n' + (f"cat <<'ANSWER'\n{answer}\nANSWER\n" if answer is not None else 'exit 255\n'))
        fake.chmod(0o755)
        env = {**os.environ, 'MIN_UPTIME_S': str(min_uptime), 'UPTIME_GATE_TMO': '/nonexistent'}
        start = time.monotonic()
        result = subprocess.run(['/bin/bash', str(GATE), str(fake)], capture_output=True, text=True, env=env, timeout=60)
        return result, time.monotonic() - start


class UptimeGate(unittest.TestCase):
    def test_real_line(self):
        result, _ = gate('{ sec = 1797280150, usec = 123456 } Tue Dec 15 04:29:10 2026\n1797280350')
        self.assertEqual(result.returncode, 0)
        self.assertIn('uptime 200 s >= 120 s', result.stdout)

    def test_usec_longer_than_sec_is_not_the_boot_time(self):
        result, _ = gate('{ sec = 1797280150, usec = 99999999999 } Tue Dec 15 04:29:10 2026\n1797280350')
        self.assertIn('uptime 200 s >= 120 s', result.stdout)

    def test_short_uptime_waits_the_gap(self):
        result, elapsed = gate('{ sec = 1797280150, usec = 999999 } Tue Dec 15 04:29:10 2026\n1797280160', min_uptime=12)
        self.assertIn('uptime 10 s < 12 s: waiting 4 s before reset fastboot', result.stdout)
        self.assertGreaterEqual(elapsed, 4)

    def test_no_answer_no_wait(self):
        for answer in (None, 'Host is down', ''):
            with self.subTest(answer=answer):
                result, elapsed = gate(answer)
                self.assertEqual(result.returncode, 0)
                self.assertIn('no ssh answer: no wait', result.stdout)
                self.assertLess(elapsed, 10)


if __name__ == '__main__':
    unittest.main()
