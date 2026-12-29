#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read W-260's display counters: the frame-timeline ring and the kernel period lines.

    python3 tooling/regress/w260-counters.py [TRACE_FILE] [--log FILE] [--json]
    python3 tooling/regress/w260-counters.py --self-test

Read-only and non-AppleScript. Without TRACE_FILE, reads `sysctl -b machdep.piano_trace_display`
on the tablet (root, or an unprivileged read of the opaque sysctl). The frame-timeline ring is
`package/include/PianoFrameTrace.h`: SwapPace entries (kind 28) carry each evaluated swap's
requested continuous ticks and GopTimedPresent decision, so a 30/48 fps Weather capture can be
split into app-quantized targets (CADisplayLink ProMotion rates) and driver deferrals.
"""
import argparse
import json
import math
import statistics
import struct
import subprocess
import sys
from collections import Counter

MAGIC = 0x31525445   # "ETR1"
HEADER = struct.Struct('<8I2Q')
ENTRY = struct.Struct('<QIIII')
RATES = (24, 30, 40, 48, 60, 80, 120)   # 120 Hz ProMotion presentation intervals
DECISIONS = ('due', 'early', 'needs_phase', 'ordinary_unphased', 'latch_escape')
KINDS = {'submit': 16, 'program': 17, 'shown': 21, 'vsync': 24, 'pace': 28}


def decode(data):
    if len(data) < HEADER.size:
        raise SystemExit(f'trace: short header ({len(data)} bytes)')
    magic, version, entry_bytes, capacity, on, numer, denom, _reserved, next_slot, now = HEADER.unpack_from(data)
    if magic != MAGIC or entry_bytes != ENTRY.size or capacity == 0:
        raise SystemExit(f'trace: bad header magic={magic:#x} version={version} entry={entry_bytes} capacity={capacity}')
    available = (len(data) - HEADER.size) // ENTRY.size
    count = min(capacity, available, next_slot if next_slot < capacity else capacity)
    slots = []
    if count:
        start = (next_slot - count) % capacity if next_slot else 0
        for i in range(count):
            off = HEADER.size + ((start + i) % capacity) * ENTRY.size
            t, kind, a, b, c = ENTRY.unpack_from(data, off)
            if t and 1 <= kind <= 31:
                slots.append({'t': t, 'kind': kind, 'a': a, 'b': b, 'c': c})
    slots.sort(key=lambda e: e['t'])
    return {'capacity': capacity, 'written': next_slot, 'on': on, 'numer': numer, 'denom': denom,
            'now': now, 'wrapped': next_slot > capacity, 'entries': slots}


def classify_hz(hz):
    if not math.isfinite(hz) or hz <= 0:
        return None
    return min(RATES, key=lambda r: abs(hz - r) / r)


def summarize(trace):
    numer, denom = trace['numer'], trace['denom']
    ticks_to_ns = (lambda ticks: ticks * numer / denom) if numer and denom else None
    counts = Counter()
    pace = Counter()
    phased = Counter()
    requested = Counter()
    requests = []
    seen = set()
    shown_periods = []
    shown_latches = 0
    shown_new = 0
    vsync_us = []
    for e in trace['entries']:
        kind, a, b, c = e['kind'], e['a'], e['b'], e['c']
        if kind == KINDS['submit']:
            counts['submitted'] += 1
        elif kind == KINDS['program']:
            counts['programmed'] += 1
        elif kind == KINDS['shown']:
            counts['shown'] += 1
            if b & 1:
                shown_latches += 1
            if b & 2:
                shown_new += 1
            if kind == KINDS['shown'] and c and ticks_to_ns:
                shown_periods.append(ticks_to_ns(c))
        elif kind == KINDS['vsync']:
            counts['vsync'] += 1
            if b:
                vsync_us.append(b)
        elif kind == KINDS['pace']:
            decision = c & 0xff
            name = DECISIONS[decision] if decision < len(DECISIONS) else f'decision_{decision}'
            pace[name] += 1
            phased['phased' if c & 0x100 else 'unphased'] += 1
            key = (a, b)
            if key not in seen:
                seen.add(key)
                requests.append(b)
    intervals_ns = []
    if ticks_to_ns and len(requests) > 1:
        logical = requests[0]
        previous = requests[0]
        for value in requests[1:]:
            delta = (value - previous) & 0xffffffff
            if delta >= 1 << 31:
                delta -= 1 << 32
            logical += delta
            previous = value
            if logical > logical - delta and delta > 0:
                intervals_ns.append(ticks_to_ns(delta))
    hz_values = [1e9 / ns for ns in intervals_ns if ns > 0]
    quantized = Counter()
    for hz in hz_values:
        nearest = classify_hz(hz)
        if nearest and abs(hz - nearest) <= nearest * 0.02:
            quantized[f'{nearest}Hz'] += 1
        else:
            quantized['off_grid'] += 1
    def pct(values, q):
        if not values:
            return None
        ordered = sorted(values)
        return ordered[min(len(ordered) - 1, int(q * (len(ordered) - 1) + 0.5))]
    return {
        'trace': {'capacity': trace['capacity'], 'written': trace['written'], 'wrapped': trace['wrapped'],
                  'entries': len(trace['entries']), 'timebase': [numer, denom]},
        'swap_counts': {'submitted': counts['submitted'], 'programmed': counts['programmed'],
                        'shown': counts['shown'], 'latched': shown_latches, 'new_frames': shown_new,
                        'vsync': counts['vsync']},
        'pace': dict(pace),
        'pace_phase': dict(phased),
        'requested': {'samples': len(hz_values), 'quantized': dict(quantized),
                      'hz_p50': pct(hz_values, 0.50), 'hz_p95': pct(hz_values, 0.95),
                      'interval_ms_p50': pct(intervals_ns, 0.50) / 1e6 if intervals_ns else None},
        'shown_period_ns_p50': pct(shown_periods, 0.5),
        'vsync_us': {'count': len(vsync_us), 'p50': pct(vsync_us, 0.5), 'p95': pct(vsync_us, 0.95),
                     'max': max(vsync_us) if vsync_us else None},
    }


def read_trace(path):
    if path == '-':
        return sys.stdin.buffer.read()
    if path:
        return open(path, 'rb').read()
    result = subprocess.run(['/usr/sbin/sysctl', '-b', 'machdep.piano_trace_display'],
                            capture_output=True, check=False)
    if result.returncode:
        raise SystemExit('trace: sysctl machdep.piano_trace_display failed (supply a saved trace file)')
    return result.stdout


def _num(values):
    return [int(x) for x in values]


def summarize_log(path):
    """Last timed-present / frame-info / period counters from a kernel log."""
    import re
    text = open(path, errors='replace').read()
    out = {}
    patterns = {
        'timed_present': re.compile(r'timed-present: mode=(\d+) phase=(\d+) evaluated=(\d+) deferred=(\d+) '
                                    r'escapes=(\d+) estimates=(\d+) period_ns=(\d+)'),
        'frame_info': re.compile(r'frame info: mode (\d+) phase (-?\d+) us send (\d+); since boot (\d+) schema queries, '
                                 r'(\d+) masks \((\d+) refused\), (\d+) swaps reported with their latch, (\d+) without one '
                                 r'\(not flipped or send 0: nothing sent; (\d+) latched while send 0\), (\d+) packets, '
                                 r'(\d+) send errors, (\d+) times that did not advance, (\d+) no port'),
        'vbl_period': re.compile(r'period (\d+) ms: (\d+) VBL ticks, (\d+) times the tick stopped while nothing moved'),
    }
    fields = {
        'timed_present': ('mode', 'phase', 'evaluated', 'deferred', 'escapes', 'estimates', 'period_ns'),
        'frame_info': ('mode', 'phase_us', 'send', 'queries', 'masks', 'bad_masks', 'stamped', 'unstamped',
                       'held', 'packets', 'send_errors', 'not_advancing', 'no_port'),
        'vbl_period': ('ms', 'ticks', 'idle_stops'),
    }
    for name, pattern in patterns.items():
        matches = pattern.findall(text)
        if matches:
            out[name] = dict(zip(fields[name], _num(matches[-1])))
    return out


def self_test():
    entries = []
    def add(t, kind, a=0, b=0, c=0):
        entries.append(ENTRY.pack(t, kind, a, b, c))
    # 24 MHz host ticks with the tablet's 125/3 ns timebase: 400000 ticks = 16.667 ms (60 Hz).
    add(1_000_000, KINDS['submit'], 1)
    add(1_000_100, KINDS['pace'], 1, 0, 1 | 0x100)
    add(1_100_000, KINDS['program'], 1)
    add(1_400_100, KINDS['pace'], 2, 400_000, 0 | 0x100)
    add(1_800_100, KINDS['pace'], 3, 800_000, 2)
    add(1_800_200, KINDS['shown'], 1, 3, 200_000)
    add(1_800_300, KINDS['vsync'], 1, 8333, 3)
    add(2_200_200, KINDS['shown'], 2, 3, 200_000)
    body = b''.join(entries)
    header = HEADER.pack(MAGIC, 2, ENTRY.size, 8, 0, 125, 3, 0, len(entries), 2_000_000)
    trace = decode(header + body)
    summary = summarize(trace)
    assert summary['trace']['entries'] == len(entries)
    assert summary['pace'] == {'due': 1, 'early': 1, 'needs_phase': 1}, summary['pace']
    assert summary['pace_phase'] == {'phased': 2, 'unphased': 1}, summary['pace_phase']
    assert summary['requested']['quantized'] == {'60Hz': 2}, summary['requested']
    assert summary['swap_counts']['submitted'] == 1 and summary['swap_counts']['shown'] == 2
    assert summary['vsync_us']['p50'] == 8333
    print('w260-counters self-test: ok')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('trace', nargs='?', help='raw machdep.piano_trace_display dump (default: sysctl)')
    parser.add_argument('--log', help='kernel log text to read timed-present / frame info / period counters from')
    parser.add_argument('--json', action='store_true')
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    out = summarize(decode(read_trace(args.trace)))
    if args.log:
        out['log'] = summarize_log(args.log)
    if args.json:
        print(json.dumps(out, indent=2, sort_keys=True))
        return
    t = out['trace']
    print(f"trace: {t['entries']}/{t['capacity']} entries, written={t['written']}, wrapped={t['wrapped']}, "
          f"timebase={t['timebase'][0]}/{t['timebase'][1]}")
    c = out['swap_counts']
    print(f"swaps: submitted={c['submitted']} programmed={c['programmed']} shown={c['shown']} "
          f"latched={c['latched']} new_frames={c['new_frames']} vsync={c['vsync']}")
    print('pace:', ' '.join(f'{k}={out["pace"].get(k, 0)}' for k in DECISIONS),
          f"phased={out['pace_phase'].get('phased', 0)} unphased={out['pace_phase'].get('unphased', 0)}")
    r = out['requested']
    print(f"requested: samples={r['samples']} hz_p50={r['hz_p50']} hz_p95={r['hz_p95']} "
          f"interval_ms_p50={r['interval_ms_p50']} quantized={r['quantized']}")
    print(f"shown_period_ns_p50={out['shown_period_ns_p50']} vsync_us={out['vsync_us']}")
    if 'log' in out:
        print('log:', json.dumps(out['log'], sort_keys=True))


if __name__ == '__main__':
    main()
