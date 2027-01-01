#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the panel was given while Photos scrolled: pictures a second, the stops and what ended them, and whose GPU time a picture took.

    judge.py FOLDER          pictures.txt, before.txt and after.txt of photos-drag.sh

A stop is 70 to 160 ms between two pictures (longer: the list stood still). Movement is any run of pictures without more than 160 ms between.
Exit 1 when a stop ended in a copy by the processor: that is the defect of W-547.
"""
import re
import sys
from pathlib import Path

STOP, REST = 0.070, 0.160


def pictures(text):
    """(seconds, was it a copy) of each new desktop picture, in order; a pointer's move is none."""
    out = []
    for line in text.splitlines():
        words = line.split()
        if not line.startswith('#') or len(words) < 5 or words[4] == 'cursor' or 'kinds=---c' in words:
            continue
        # t=MILLISECONDS.MICROSECONDS, the second number within the whole second
        ms, us = re.search(r' t=(\d+)\.(\d+)', line).groups()
        out.append((int(ms) // 1000 + int(us) / 1e6, words[4] == 'boot'))
    return out


def counter(text, name):
    found = re.search(rf'(?:^|\s){re.escape(name)}[= ](\d+)', text)
    return int(found[1]) if found else 0


def gpu(text):
    rows = re.findall(r'^p row=\d+ pid=(\d+) .*?jobs=(\d+) .*?gpu_us=(\d+) name=(.*)$', text, re.M)
    return {(pid, name): int(us) for pid, _, us, name in rows if pid != '0'}


def judge(trace, before, after):
    shown = pictures(trace)
    gaps = [(b[0] - a[0], b[1]) for a, b in zip(shown, shown[1:])]
    moving = [gap for gap in gaps if gap[0] < REST]
    seconds = sum(gap[0] for gap in moving)
    stops = [gap for gap in moving if gap[0] >= STOP]
    start, end = gpu(before), gpu(after)
    flips = counter(after, 'hits') - counter(before, 'hits')
    copies = counter(after, 'fallbacks') - counter(before, 'fallbacks')
    spent = {name: us - start.get((pid, name), 0) for (pid, name), us in end.items() if us > start.get((pid, name), 0)}
    return {
        'pictures a second': len(moving) / seconds if seconds else 0.0,
        'seconds of movement': seconds,
        'stops': len(stops),
        'stops that end in a copy': sum(gap[1] for gap in stops),
        'flips': flips,
        'copies': copies,
        'refused for a writer': counter(after, 'lease-locked-ring-busy') - counter(before, 'lease-locked-ring-busy'),
        'gpu ms a picture': {name: us / 1000 / (flips + copies) for name, us in sorted(spent.items(), key=lambda e: -e[1])[:4]} if flips + copies else {},
    }


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    folder = Path(sys.argv[1])
    result = judge(*((folder / name).read_text(errors='replace') for name in ('pictures.txt', 'before.txt', 'after.txt')))
    for name, value in result.items():
        if isinstance(value, dict):
            value = ', '.join(f'{who} {ms:.1f}' for who, ms in value.items())
        print(f'{name}: {value:.1f}' if isinstance(value, float) else f'{name}: {value}')
    return 1 if result['stops that end in a copy'] else 0


if __name__ == '__main__':
    sys.exit(main())
