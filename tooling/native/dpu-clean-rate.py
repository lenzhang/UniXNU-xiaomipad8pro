#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the check and the clean before a flip cost, from PianoDpu's `clean:` lines.

    dpu-clean-rate.py FILE [...]        a console capture, or the text of machdep.piano_dpu_snapshot read more than once

PianoDpu prints its cumulative counters about once a minute while frames are shown. For each boot in FILE (the counters start again) the
tool prints the difference between the first and the last sample and, over the intervals with at least --min-flips frames, the smallest,
the median and the largest cost per shown frame. The first sample holds the maps of the boot, so it is a starting point only. The lines
of kernels before k27 0174 read the same way; what they do not have is 0.
"""
import argparse
from pathlib import Path
import re
from statistics import median
import sys

SHOWN = re.compile(r'PianoDpu: clean: (shown \d+ maps \d+ .*)|^clean: (shown \d+ maps \d+ .*)')
REASON = re.compile(r'clean: fallback ((?:[a-z-]+ \d+ ?)+)')
TIME = re.compile(r'clean: pixel-us (\d+) check-us (\d+)')
COUNTS = ('maps', 'evictions', 'init', 'renewed', 'skip', 'failed')


def pairs(text):
    return {name: int(value) for name, value in re.findall(r'([a-z-]+) (\d+)', text)}


def samples(text):
    """The complete samples, in order: the three lines follow each other; one a full console cut is left out."""
    out, now = [], None
    for line in text.splitlines():
        if m := SHOWN.search(line):
            now = {'counts': pairs(m[1] or m[2])}
        elif now and (m := REASON.search(line)):
            now['reasons'] = pairs(m[1])
        elif now and (m := TIME.search(line)):
            now['pixel'], now['check'] = int(m[1]), int(m[2])
            if 'reasons' in now:
                out.append(now)
            now = None
    return out


def boots(found):
    out = []
    for sample in found:
        if not out or sample['counts']['shown'] < out[-1][-1]['counts']['shown']:
            out.append([])
        out[-1].append(sample)
    return out


def report(boot, least):
    first, last = boot[0], boot[-1]
    shown = last['counts']['shown'] - first['counts']['shown']
    if not shown:
        return None
    counts = {name: last['counts'].get(name, 0) - first['counts'].get(name, 0) for name in COUNTS}
    reasons = {name: value - first['reasons'].get(name, 0) for name, value in last['reasons'].items() if value - first['reasons'].get(name, 0)}
    rates = [(b['check'] - a['check']) / flips for a, b in zip(boot, boot[1:])
             if (flips := b['counts']['shown'] - a['counts']['shown']) >= least]
    return {'shown': shown, **counts, 'fallback': reasons, 'check': (last['check'] - first['check']) / shown,
            'pixel': (last['pixel'] - first['pixel']) / shown, 'rates': rates}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('files', nargs='+', type=Path)
    parser.add_argument('--min-flips', type=int, default=100)
    args = parser.parse_args()
    printed = False
    for path in args.files:
        for number, boot in enumerate(boots(samples(path.read_text(errors='replace'))), 1):
            r = report(boot, args.min_flips)
            if not r:
                continue
            printed = True
            print(f'{path.name} boot {number}: shown {r["shown"]} ' + ' '.join(f'{name} {r[name]}' for name in COUNTS) + '; cleaned by row: '
                  + (', '.join(f'{name} {value}' for name, value in r['fallback'].items()) or 'none'))
            print(f'  check {r["check"]:.2f} us and clean {r["pixel"]:.2f} us per shown frame' + (
                f'; check over {len(r["rates"])} intervals: {min(r["rates"]):.2f} / {median(r["rates"]):.2f} / {max(r["rates"]):.2f} us'
                if r['rates'] else ''))
    if not printed:
        print('no two samples of one boot', file=sys.stderr)
    return 0 if printed else 1


if __name__ == '__main__':
    sys.exit(main())
