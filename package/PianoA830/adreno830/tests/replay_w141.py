# SPDX-License-Identifier: MIT
"""Convert the saved offline ABAB traces to test_a830dcvs --w141 input.

Only measured flip times, panel ticks and cumulative XO busy time enter the
fixture. Do not infer actual per-fence arrival or retirement from these logs.
"""
import bisect
import json
from pathlib import Path
import re
import sys

root = Path(sys.argv[1])
samples = []
for line in (root / 'series.txt').read_text().splitlines():
    if line.startswith('G '):
        match = re.search(r'at_us=(\d+).*?\|busy_us (\d+)', line)
        if match:
            samples.append(tuple(map(int, match.groups())))
assert samples == sorted(samples)
times = [t for t, _ in samples]
for n in range(1, 7):
    for arm in 'AB':
        trace = json.loads((root / f'flips-finder-{arm}{n}.json').read_text())
        previous = int(trace['start_us'])
        for t, tick in trace['flips']:
            i = bisect.bisect_left(times, t)
            assert 0 < i < len(samples) and previous < t
            span = times[i] - times[i-1]
            busy = samples[i][1] - samples[i-1][1]
            assert 0 <= busy <= span
            print(t - previous, tick, round(busy * 1000 / span))
            previous = t
        print(0, 0, 0)
