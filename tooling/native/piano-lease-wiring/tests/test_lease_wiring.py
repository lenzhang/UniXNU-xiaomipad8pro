#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""lease-wiring.sh with made-up counters: its verdicts, the differences it prints, and Low Power Mode's state given back."""
import os
from pathlib import Path
import subprocess
import tempfile

script = Path(__file__).resolve().parents[1] / 'lease-wiring.sh'
STUBS = {
    'id': 'case ${2:-} in "") echo 0 ;; *) echo 501 ;; esac',
    'stat': 'cat "$FIX/user"',
    'sleep': 'echo x >> "$FIX/slept"',
    'launchctl': 'exit 0',
    'notifyutil': 'case $1 in -g) echo "$2 $(cat "$FIX/saver")" ;; -s) echo "$3" > "$FIX/saver" ;; esac',
    'ioreg': 'r=144; [ "$(cat "$FIX/saver")$(cat "$FIX/follows")" = 1yes ] && r=60; echo "  | \\"PianoRefreshHz\\" = $r"',
    'sysctl': 'n=; [ -e "$FIX/slept" ] && n=2; echo "waitsplit: calls 1"; cat "$FIX/lease$n"',
    'dmesg': 'n=; [ -e "$FIX/slept" ] && n=2; echo "NativeGopDisplay: swap-v2 driver=3 family=1"; cat "$FIX/drops$n"',
}


def run(lease, drops, follows='yes', user='someone', saver='0', *args):
    with tempfile.TemporaryDirectory() as temp:
        fix = Path(temp)
        for name, body in STUBS.items():
            (fix / name).write_text('#!/bin/bash\n' + body + '\n')
            (fix / name).chmod(0o755)
        for name, value in {'user': user, 'saver': saver, 'follows': follows,
                            'lease': 'lease pages: known 100 compared 7', 'lease2': f'lease pages: known {lease[0]} compared {lease[1]}',
                            'drops': 'NativeGopDisplay: swap-v2 driver=5 family=1',
                            'drops2': f'NativeGopDisplay: swap-v2 driver={drops} family=1'}.items():
            (fix / name).write_text(value + '\n')
        env = {**os.environ, 'PATH': f'{fix}:/usr/bin:/bin', 'FIX': str(fix)}
        got = subprocess.run(['/bin/bash', script, *(args or ['2'])], env=env, capture_output=True, text=True)
        return got.returncode, got.stdout + got.stderr, (fix / 'saver').read_text().strip()


code, out, saver = run((400, 9), 12)
assert code == 0 and 'PASS' in out and saver == '0', out
assert 'rate changes: 4, now 144 Hz' in out and 'shown: 7\n' in out and 'display: 302, ' in out and 'was new: 2\n' in out, out
code, out, saver = run((400, 9), 5)
assert code == 0 and 'WEAK' in out and 'PASS' not in out, out
code, out, saver = run((400, 9), 12, follows='no')
assert code == 3 and 'VOID: the rate' in out and saver == '0', out
code, out, saver = run((100, 7), 12)
assert code == 3 and 'VOID: no surface' in out, out
code, out, saver = run((400, 9), 12, saver='1')
assert code == 1 and saver == '1', out   # the user's own Low Power Mode is left alone
assert run((400, 9), 12, 'yes', '_windowserver')[0] == 1
assert run((400, 9), 12, 'yes', 'someone', '0', '99')[0] == 2
print('PASS: lease-wiring.sh, seven made-up runs')
