#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""fullscreen-picture.sh on made-up traces: a layer that no plane shows, one from before the run, video, a desktop that plays, one that stands."""
import os
from pathlib import Path
import subprocess
import tempfile

script = Path(__file__).resolve().parents[1] / 'fullscreen-picture.sh'
STUBS = {
    'id': 'echo 0',
    'sleep': 'n=$(cat "$FIX/n"); echo $((n + 1)) > "$FIX/n"',
    'sysctl': 'case $2 in *flip_trace) cat "$FIX/trace$(cat "$FIX/n")" ;; *gpu_frames) cat "$FIX/gpu$(cat "$FIX/n")" ;; esac',
    'ioreg': 'echo \'  | "IOMFBNumLayers" = {"MaxNumLayers"=1}\'; echo \'  | "IOMFBSupportsGPLite" = Yes\'',
}


def line(number, swap, kinds, kind='base', op='-', cur='-'):
    return (f'#{number} t=1.000000 complete=1.000000 swap={swap} {kind} base=00000001 prev=00000002 layers=01 kinds={kinds} op={op} '
            f'res=shown cur={cur} covered=0 flags=LB')


def run(before, during):
    with tempfile.TemporaryDirectory() as temp:
        fix = Path(temp)
        for name, body in STUBS.items():
            (fix / name).write_text('#!/bin/bash\n' + body + '\n')
            (fix / name).chmod(0o755)
        (fix / 'n').write_text('0\n')
        # Two reads of a ring that still holds the older presents: every present counts once.
        half = len(during) // 2
        for index, lines in enumerate((before, before + during[:half], before + during)):
            (fix / f'trace{index}').write_text('\n'.join(['flip trace: head'] + lines) + '\n')
            (fix / f'gpu{index}').write_text(f'hits=1\np row=1 pid=9 role=app open=1 jobs={5 + 30 * index} untimed=0 gpu_us=1 name=Some Player\n')
        env = {**os.environ, 'PATH': f'{fix}:/usr/bin:/bin', 'FIX': str(fix)}
        return subprocess.run(['/bin/bash', script, '1'], env=env, check=True, capture_output=True, text=True).stdout


window = [line(n, n, 'b---') for n in range(1, 9)]
old = window[:-1] + [line(8, 8, 'ob--')]
got = run(window, [line(9, 9, 'ob--'), line(10, 40, '-b--')])
assert 'LOST AT THE HANDOVER' in got and 'slot 0, and' in got and '32 swaps, 2 desktop pictures' in got, got
assert '60 Some Player' in got and 'MaxNumLayers' in got and 'pointer moves on its own plane: 0' in got, got
got = run(old + [line(9, 9, '-b--')], [line(10, 40, '-b--')])
assert 'the desktop is in slot 1, so' in got, got
got = run(window, [line(9, 9, '-bv-'), line(10, 10, '--v-')])
assert 'VIDEO LAYER' in got and 'slot 2' in got, got
# A layer from an earlier full screen is history: it is still in the ring, and not on the panel.
playing = [line(n, n, 'b---') for n in range(20, 30)] + [line(n, n, '---c', 'cursor', 'm', 'shown') for n in range(30, 34)]
got = run(old + [line(9, 9, 'b---')], playing)
assert 'NOT LOST IN THE DISPLAY PATH' in got and '10 desktop pictures' in got and 'pointer moves on its own plane: 4' in got, got
assert 'NO NEW PICTURES' in run(window, [line(9, 9, 'b---')])
assert 'NO NEW PICTURES' in run(window, [])
assert subprocess.run(['/bin/bash', script, '90'], capture_output=True).returncode == 2
print('PASS: the step where a full-screen picture is lost, on six made-up traces')
