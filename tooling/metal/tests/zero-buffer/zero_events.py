#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Sort the refused-allocation lines of WindowServer's log, one verdict per event (W-258).

    python3 zero_events.py LOG [--console CONSOLE] [--boot 'YYYY-MM-DD HH:MM:SS' ...] [--json]

LOG is `log show` output with the com.unixnu.piano.direct lines (a smoke's ws-lines.txt). CONSOLE is the kernel console of the LAST
boot in LOG. --boot gives a boot's time, for the event's offset from it.

What the driver prints, and what this reads out of it:
  - "direct-failure first" is one line per process and per (reason, op, cause): its count is always 1, whatever follows. The same key
    prints again at 10, 100, 1000 and 10000, so an event's count is a range, exact only where a summary line gives the total.
  - A window of N minutes can hold several boots, and a rebooted tablet gives WindowServer the same pid again. A process therefore
    ends where the pid changes, at a --boot time, where the hold counter falls, or where a "first" line repeats its key.

Exit 0: every event has a verdict. 3: an event needs a person (not an empty request). 2: the log cannot answer (no known positive).
"""
import argparse
import datetime
import json
import re
import sys

LINE = re.compile(r'^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)\s+\S+\s+WindowServer\[(\d+):[0-9a-f]+\]\s+(?:\[[^\]]*\]\s+)?(.*)$')
HOLD = re.compile(r'display_hold_lifecycle taken=(\d+) ended=(\d+) refused=(\d+) failed=(\d+) strays=(\d+) errors=(\d+)')
EVENT = re.compile(r'direct-failure (first|milestone) reason=(\w+) count=(\d+) ?(.*)$')
SUMMARY = re.compile(r'direct-failure summary total=(\d+)(.*)$')
MILESTONES = (10, 100, 1000, 10000)
# kIOReturnNoResources / kIOReturnNoMemory, as the two engines print a status (hex, or std::system_error's text and number).
TABLE = re.compile(r'e00002be|e00002bd|-536870210|-536870211|BO table|no free slot', re.I)
EMPTY, INVALID, TABLE_FULL, OTHER = 'empty-request', 'invalid-range', 'table-or-memory', 'other-refusal'


def when(text):
    return datetime.datetime.strptime(text, '%Y-%m-%d %H:%M:%S.%f' if '.' in text else '%Y-%m-%d %H:%M:%S')


def verdict(reason, detail):
    if TABLE.search(detail):
        return TABLE_FULL
    size = re.search(r'\bsize=(\d+)', detail)
    if reason == 'creation_buffer_refused' and size and int(size[1]) == 0:
        return EMPTY
    if 'invalid Direct no-copy host range' in detail or 'invalid host buffer range' in detail:
        return INVALID
    return OTHER


def processes(lines, boots=()):
    """The log cut into WindowServer processes: {'pid', 'holds': [(time, taken, bad)], 'events': [...], 'summaries': [...]}."""
    found, current, keys = [], None, set()
    for line in lines:
        match = LINE.match(line)
        if not match:
            continue
        time, pid, text = when(match[1]), int(match[2]), match[3]
        hold, event, summary = HOLD.search(text), EVENT.search(text), SUMMARY.search(text)
        if not (hold or event or summary):
            continue
        key = event and (event[2], event[4])
        if (current is None or pid != current['pid'] or any(current['end'] < b <= time for b in boots) or (event and event[1] == 'first' and key in keys) or
                (hold and current['holds'] and int(hold[1]) < current['holds'][-1][1])):
            old, current, keys = current, {'pid': pid, 'start': time, 'holds': [], 'events': [], 'summaries': []}, set()
            found.append(current)
            if old and hold and pid == old['pid'] and old['holds']:
                # Same pid in the next boot: what was logged since the old counter's last line is the new process's when it lies
                # nearer to the new counter's first line (a process prints one about every 10 s, a restart takes longer).
                last = old['holds'][-1][0]
                for name in ('events', 'summaries'):
                    rows = old[name]
                    stamp = (lambda row: row['time']) if name == 'events' else (lambda row: row[0])
                    current[name] = [row for row in rows if stamp(row) > last and time - stamp(row) < stamp(row) - last]
                    old[name] = [row for row in rows if row not in current[name]]
                keys = {(row['reason'], row['detail']) for row in current['events']}
                old['end'] = last
                current['start'] = min([time] + [row['time'] for row in current['events']])
        current['end'] = time
        if hold:
            current['holds'].append((time, int(hold[1]), sum(int(hold[i]) for i in (3, 4, 5, 6))))
        elif summary:
            current['summaries'].append((time, dict((k, int(v)) for k, v in re.findall(r'(\w+)=(\d+)', summary[2]))))
        elif event[1] == 'first':
            keys.add(key)
            current['events'].append({'time': time, 'reason': event[2], 'detail': event[4], 'seen': 1})
        else:
            for row in reversed(current['events']):
                if row['reason'] == event[2] and row['detail'].split(' ')[0] == event[4].split(' ')[0]:
                    row['seen'] = int(event[3])
                    break
    return found


def bounds(process, event):
    """(least, most, last summary (time, exact count)) of this event's key; most is None past the last milestone."""
    alone = sum(row['reason'] == event['reason'] for row in process['events']) == 1
    counts = [(time, row.get(event['reason'], 0)) for time, row in process['summaries'] if time >= event['time']] if alone else []
    least = max([event['seen']] + [count for _, count in counts])
    return least, next((m - 1 for m in MILESTONES if m > least), None), counts[-1] if counts else None


def report(lines, console=None, boots=()):
    rows, found = [], processes(lines, boots)
    for index, process in enumerate(found):
        for event in process['events']:
            least, most, summed = bounds(process, event)
            before = [h for h in process['holds'] if h[0] <= event['time']]
            after = [h for h in process['holds'] if h[0] > event['time']]
            offsets = [(event['time'] - b).total_seconds() for b in boots if b <= event['time']]
            row = {'time': str(event['time'])[:23], 'process': index + 1, 'pid': process['pid'], 'reason': event['reason'],
                   'detail': event['detail'], 'verdict': verdict(event['reason'], event['detail']),
                   'count_least': least, 'count_most': most, 'exact_at': [str(summed[0])[:23], summed[1]] if summed else None,
                   'boot_offset_s': round(min(offsets), 1) if offsets else None,
                   'frames_before': before[-1][1] if before else None,
                   'frames_after': after[-1][1] if after else None,
                   'last_frame_line': str(after[-1][0])[:23] if after else None,
                   'display': 'missing' if not after else
                              'bad' if after[-1][2] > (before[-1][2] if before else 0) else
                              'went on' if after[-1][1] > (before[-1][1] if before else after[0][1] - 1) else 'stopped',
                   'kernel': None}
            if console is not None and index == len(found) - 1:
                places = [int(n) for n in re.findall(r'refused for want of a place (\d+)', console)]
                tables = [int(n) for n in re.findall(r'refused tables (\d+)', console)]
                login = re.search(r'loginwindow opens the accelerator[^\n]*\(at (\d+) ms\)', console)
                row['kernel'] = {'places_refused': max(places, default=None), 'tables_refused': max(tables, default=None),
                                 'loginwindow_ms': int(login[1]) if login else None}
            rows.append(row)
    return {'processes': len(found), 'hold_lines': sum(len(p['holds']) for p in found), 'events': rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('log')
    parser.add_argument('--console')
    parser.add_argument('--boot', action='append', default=[], type=when)
    parser.add_argument('--json', action='store_true')
    args = parser.parse_args()
    with open(args.log, errors='replace') as stream:
        lines = stream.read().splitlines()
    console = open(args.console, errors='replace').read() if args.console else None
    result = report(lines, console, args.boot)
    if args.json:
        print(json.dumps(result, indent=1))
    else:
        for n, row in enumerate(result['events'], 1):
            most = '?' if row['count_most'] is None else row['count_most']
            print(f"event {n}: {row['time']} process {row['process']} (pid {row['pid']}) {row['verdict']} "
                  f"{row['reason']} {row['detail']}")
            print(f"  count {row['count_least']}..{most}{' (exactly %d until %s)' % (row['exact_at'][1], row['exact_at'][0]) if row['exact_at'] else ''}; "
                  f"boot +{row['boot_offset_s'] if row['boot_offset_s'] is not None else 'missing'} s; frames "
                  f"{row['frames_before'] if row['frames_before'] is not None else 'missing'} -> "
                  f"{row['frames_after'] if row['frames_after'] is not None else 'missing'}: display {row['display']}; "
                  f"kernel {row['kernel'] or 'missing'}")
        print(f"{len(result['events'])} events in {result['processes']} WindowServer processes, {result['hold_lines']} hold lines")
    if not result['hold_lines']:
        print('MISSING: no display_hold_lifecycle line, so an absent refusal proves nothing', file=sys.stderr)
        return 2
    return 3 if any(row['verdict'] != EMPTY for row in result['events']) else 0


if __name__ == '__main__':
    sys.exit(main())
