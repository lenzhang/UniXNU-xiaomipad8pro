#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the actual policy and require every mutated version to fail a check."""
import os
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
mutations = [
    ('value ? value : "0"', 'value ? value : "auto"'),
    ('option == "1"', 'option == "0"'),
    ('!merge ?', 'false ?'),
    ('!observed &&', 'true &&'),
    ('work.dispatch_count < dispatches', 'work.dispatch_count <= dispatches'),
    ('work.estimated_threads < threads', 'work.estimated_threads <= threads'),
    ('pending.estimated_threads >= threads', 'pending.estimated_threads > threads'),
    ('next.dispatch_count > ibLimit - pending.dispatch_count', 'next.dispatch_count > ibLimit'),
    ('mode == Mode::automatic && pending.', 'pending.'),
    ('if (!threads)', 'if (threads)'),
    ('indirect ? UINT64_MAX : count', 'count'),
    ('boxes *= 2', 'boxes *= 1'),
    ('a * b;', 'a * b + 1;'),
    ('? UINT64_MAX : a + b', '? 0 : a + b'),
    ('? UINT64_MAX : a * b', '? 0 : a * b'),
    ('parsed.ptr == end &&', ''),
    ('&& value ? value', '? value'),
]
source = (here / 'DirectCoalesce.inc').read_text()
out = here.parents[1] / 'out'
out.mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(dir=out) as folder:
    path = Path(folder)
    (path / 'CoalesceTests.cpp').write_bytes((here / 'CoalesceTests.cpp').read_bytes())
    for mutation in [None, *mutations]:
        candidate = source
        if mutation:
            old, new = mutation
            if source.count(old) != 1:
                raise SystemExit(f'stale mutation {old}')
            candidate = source.replace(old, new)
        (path / 'DirectCoalesce.inc').write_text(candidate)
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', '-Wall', '-Wextra',
                        'CoalesceTests.cpp', '-o', 'check'], cwd=path, check=True)
        result = subprocess.run(['./check'], cwd=path, capture_output=True, text=True, timeout=10)
        if not mutation:
            result.check_returncode()
            print(result.stdout.strip())
        elif result.returncode != 1 or not result.stderr.startswith('FAIL '):
            raise SystemExit(f'mutation survived or crashed: {mutation}')
        else:
            print(f'{old!r} rejected by {result.stderr.strip()}')
print(f'PASS {len(mutations)} mutations')
