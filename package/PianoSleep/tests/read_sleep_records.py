# SPDX-License-Identifier: GPL-2.0-or-later
"""Decode stored Piano console or machdep.piano_sleep text on stdin to JSONL.
Snapshots are observations, never an additional completion. Feed one boot
per stream. Use elapsed supplied by the kernel, never host or uptime deltas.
"""
import json
import re
import sys


def decode(line):
    row = dict(polls=None, ipis=None, spurious=None, elapsed_ms=None)
    snapshot = re.search(r'suspends (\d+) \(aborted (\d+)\), last (\d+) ms by ([^,]+), total (\d+) ms', line)
    if snapshot:
        n, aborted, elapsed, reason, total = snapshot.groups()
        row.update(result='snapshot', attempt=int(n), aborted=int(aborted), elapsed_ms=int(elapsed),
                   reason=reason, total_ms=int(total))
        period = re.search(r'poll (\d+) ms', line)
        mask = re.search(r'wake mask (0x[0-9a-fA-F]+|\d+)', line)
        row.update(poll_ms=int(period[1]) if period else None, mask=int(mask[1], 0) if mask else None)
        return row
    match = re.search(r'piano-sleep: suspend (\d+)(.*)', line)
    if not match:
        return None
    row['attempt'] = int(match[1])
    tail = match[2]
    if tail.startswith((' cancelled before the park by ', ' cancelled during the park by ', ' aborted:')):
        row.update(result=tail.split()[0].rstrip(':'), reason=tail.strip().split(': ', 1)[0])
        if row['result'] == 'aborted':
            row['reason'] = tail.partition(': ')[2]
        return row
    wake = re.match(r': woke after (\d+)\.(\d{3}) s by ([^;]+)', tail)
    if not wake:
        return None
    row.update(result='wake', reason=wake[3].strip(), elapsed_ms=int(wake[1]) * 1000 + int(wake[2]))
    for key in ('polls', 'IPIs', 'spurious'):
        counter = re.search(r'\b(\d+) ' + key + r'\b', tail[wake.end():])
        if counter:
            row[key.lower()] = int(counter[1])
    return row


if __name__ == '__main__':
    for text in sys.stdin:
        record = decode(text)
        if record:
            print(json.dumps(record))
