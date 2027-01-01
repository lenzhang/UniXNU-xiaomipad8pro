#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026-2027, Leo Zhang. All rights reserved.
"""Counts starts of macOS and the ones that hung (W-569).

  start-hangs.py LOG [LOG ...]                          in kept console logs (plain or .zst), per build
  start-hangs.py --restart 20 --run 'ssh ACCOUNT@PAD'   restarts a tablet 20 times and waits for each start

A start in a log: one "Darwin Kernel Version" banner; replays of the retained log count once (same zone_meta address). Hung:
  attach  PianoVideo began its VideoToolbox attachment and never came out of it (the kext lock, until v1.3.7)
  mount   launchd began mount-phase-1 and no boot task after it
  watch   the kernel printed what every thread waits for, 60 s after launchd's start (k27 0238; not in a start with
          piano-waits-watch=2, which prints always)
A start that was cut off in those very seconds counts as hung too: look at the named line.

--restart asks over --run for kern.boottime, runs "sudo -n shutdown -r now" (needs a password-free sudo), and waits up to --limit
seconds for a new boottime with a WindowServer. The first start that does not come is not touched again: the run ends with exit 1, and
the USB console still answers there ("waits", then "waits kernel").
"""
import argparse
import collections
import re
import shlex
import subprocess
import sys
import time

BANNER = re.compile(rb'Darwin Kernel Version \d[^\n]*')
NO_BUILD = 'no piano-version'
MARKS = ((b'PianoVideo: AVC-4K admission', 'avc'), (b'PianoVideoVT G1: sandbox grant', 'g1'),
         (b"s after launchd's start: ", 'watch'), (b'piano-waits-watch=2', 'always'))


def starts(lines, name):
    """The starts of one log, in order: dicts with the file, the banner's line, the id, the build and the marks seen."""
    found, now = [], None
    for number, line in enumerate(lines, 1):
        if BANNER.search(line) and b'kern.version' not in line:
            now = {'at': f'{name}:{number}', 'build': NO_BUILD, 'id': None, 'tasks': [], 'marks': set()}
            found.append(now)
        if now is None:
            continue
        if now['id'] is None and (m := re.search(rb'zone_meta\s*: (0x[0-9a-f]+)', line)):
            now['id'] = m[1]
        if b'Kernel boot args' in line and (m := re.search(rb'piano-version=([\w.+-]+)', line)):
            now['build'] = m[1].decode()
        if b'Doing boot task' in line and (m := re.search(rb'launchd\|\S+ [0-9:.]+ \(([^)]*)\)', line)):
            now['tasks'].append(m[1])
        for text, mark in MARKS:
            if text in line:
                now['marks'].add(mark)
    return found


def merge(found):
    """One entry per start: a replay of the retained log, or the rest of it in the next file, adds to the first."""
    out = {}
    for start in found:
        if start['id'] is None:
            continue                       # a banner without its boot: a cut line, or a kernel that did not get that far
        first = out.setdefault(start['id'], start)
        if first is not start:
            first['tasks'] += start['tasks']
            first['marks'] |= start['marks']
            if first['build'] == NO_BUILD:
                first['build'] = start['build']
    return list(out.values())


def verdict(start):
    """'' for a good start, else why it counts as hung."""
    marks, tasks = start['marks'], start['tasks']
    if 'avc' in marks and 'g1' not in marks:
        return 'attach'
    if b'mount-phase-1' in tasks and all(t == b'mount-phase-1' for t in tasks[tasks.index(b'mount-phase-1'):]):
        return 'mount'
    return 'watch' if 'watch' in marks and 'always' not in marks else ''


def read(path):
    if path.endswith('.zst'):
        with subprocess.Popen(['zstd', '-dc', path], stdout=subprocess.PIPE) as p:
            yield from p.stdout
        if p.returncode:
            raise SystemExit(f'start-hangs: {path}: zstd failed')
    else:
        with open(path, 'rb') as f:
            yield from f


def count(paths):
    builds = collections.OrderedDict()
    hung = []
    for start in merge([s for path in paths for s in starts(read(path), path)]):
        row = builds.setdefault(start['build'], [0, 0])
        row[0] += 1
        if why := verdict(start):
            row[1] += 1
            hung.append(f"  hung ({why}): {start['at']} {start['build']}")
    for build, (n, bad) in builds.items():
        print(f'{build}: {n} starts, {bad} hung')
    print(f'all: {sum(r[0] for r in builds.values())} starts, {len(hung)} hung')
    print('\n'.join(hung), end='\n' if hung else '')
    return 1 if hung else 0


def restart(times, run, limit, ask=None, sleep=time.sleep, clock=time.monotonic):
    def ssh(command):
        try:
            r = subprocess.run([*shlex.split(run), command], capture_output=True, text=True, timeout=15, check=False)
        except subprocess.TimeoutExpired:
            return ''
        return r.stdout if r.returncode == 0 else ''
    ask = ask or ssh
    boottime = 'sysctl -n kern.boottime'
    before = ask(boottime)
    if not before:
        raise SystemExit('start-hangs: the tablet does not answer: nothing restarted')
    for i in range(1, times + 1):
        ask('sudo -n shutdown -r now')
        t0 = clock()
        while True:
            sleep(5)
            took = clock() - t0
            up = ask(f'pgrep -x WindowServer >/dev/null && {boottime}')
            if up and up != before:
                print(f'start {i} of {times}: good, answers after {took:.0f} s', flush=True)
                before = up
                break
            if took > limit:
                print(f'start {i} of {times}: HUNG or never restarted: no WindowServer in a new start after {took:.0f} s. Left as it is: '
                      'send "waits", then "waits kernel" on the USB console.', flush=True)
                print(f'{i} starts, 1 hung')
                return 1
    print(f'{times} starts, 0 hung')
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('logs', nargs='*')
    parser.add_argument('--restart', type=int, metavar='N')
    parser.add_argument('--run', help='the command that runs its last argument on the tablet')
    parser.add_argument('--limit', type=int, default=240, metavar='S')
    args = parser.parse_args()
    if args.restart:
        if not args.run or args.logs:
            parser.error('--restart needs --run and no logs')
        return restart(args.restart, args.run, args.limit)
    if not args.logs:
        parser.error('no logs')
    return count(args.logs)


if __name__ == '__main__':
    sys.exit(main())
