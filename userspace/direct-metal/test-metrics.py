#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-check a completed bundle test directory against independent IB decoding."""
import re
import runpy
import sys
from pathlib import Path

metrics = runpy.run_path(str(Path(__file__).with_name('command-metrics.py')))['metrics']
partition = metrics([
    'direct-batch commands=2',
    'direct-dispatch dwords=20',
    'direct-dispatch continuation=1 dwords=11',
    'direct-dispatch dwords=19',
    'direct-owner cb=1 regions=1 dispatch_count=1 estimated_threads=8',
    'direct-owner cb=2 regions=1 dispatch_count=1 estimated_threads=4',
])
if partition != {1: (1, 8, 31), 2: (1, 4, 19)}:
    raise SystemExit('incorrect ownership of split-grid packets')

expected = {
    'unset': (1, 1), 'large': (1, 65536), 'below': (1, 65535),
    'local': (1, 65536), 'threads': (1, 65536), 'sum': (2, 65536),
    'partial': (1, 4097), 'tasks': (2, 2), 'split': (17, 17),
    'indirect': (1, 2**64 - 1), 'many': (8, 8), 'always': (8, 8 * 65536),
}
for directory in sys.argv[1:]:
    seen = set()
    for log in sorted(Path(directory).glob('adaptive-*.log')):
        case = log.stem.removeprefix('adaptive-')
        text = log.read_text()
        rows = metrics(text.splitlines())
        decoded = re.findall(r'^mock-pm4 .*? dwords=(\d+)', text, re.M)
        if not decoded or sum(map(int, decoded)) != sum(row[2] for row in rows.values()):
            raise SystemExit(f'{log}: PM4 count mismatch')
        if any(row[2] == 0 for row in rows.values()):
            raise SystemExit(f'{log}: missing command packets')
        if case in expected and rows[1][:2] != expected[case]:
            raise SystemExit(f'{log}: incorrect logical count or estimated grid')
        if case in ('depth2', 'depth4'):
            result = re.search(r'fence_waits=(\d+) busy_retries=(\d+) peak_in_flight=(\d+)', text)
            wanted = (2, 0, 2) if case == 'depth2' else (3, 2, 2)
            if not result or tuple(map(int, result.groups())) != wanted:
                raise SystemExit(f'{log}: unexpected two-slot pressure')
        if case in ('tail5', 'tail6'):
            depth = int(case[-1])
            result = re.search(r'fence_waits=(\d+) busy_retries=(\d+) peak_in_flight=(\d+)', text)
            if len(decoded) != depth or not result or tuple(map(int, result.groups())) != (1, 0, depth):
                raise SystemExit(f'{log}: incorrect separate-IB retirement')
            if re.search(r'^mock-pm4 .* (?:cche|idle|me)=[1-9]', text, re.M):
                raise SystemExit(f'{log}: unexpected inter-command drain')
        seen.add(case)
    missing = (set(expected) | {'depth2', 'depth4', 'tail5', 'tail6', 'blit'}) - seen
    if missing:
        raise SystemExit(f'{directory}: missing cases {sorted(missing)}')
    print(f'PASS {len(seen)} traces in {directory}')
