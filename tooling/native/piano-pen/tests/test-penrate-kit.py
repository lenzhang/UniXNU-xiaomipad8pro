#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the real manifest and scheduler. Never start the agent or install anything."""
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[4]
jobs = root / 'tooling/userland/startup-jobs'
sys.path.insert(0, str(jobs.parent))
import stage

name = 'piano-pen-rate'
dest = '/usr/local/libexec/' + name
units = stage.tomllib.loads((root / 'configs/userland.toml').read_text())['unit']
entries = [unit for unit in units if unit['name'] == name]
with tempfile.TemporaryDirectory() as work:
    inventory = Path(work) / 'inventory'
    subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', jobs / 'test-scheduler.c', '-o', inventory], check=True)
    tasks = subprocess.check_output([inventory, 'inventory'], text=True).splitlines()
    rows = [line.split('\t') for line in tasks if dest in line or 'com.unixnu.' + name in line]
    assert len(entries) == len(rows) == 1, (len(entries), len(rows))
    assert rows[0][:3] == ['aqua', 'com.unixnu.' + name, '9'] and rows[0][11:] == [dest]  # AT_LOAD | ON_FAILURE
    unit, = entries
    assert unit['default_on'] and unit.get('status') != 'planned'
    spec, = unit['file']
    problems = []
    item = stage.check_file(spec, dict(unit, planned=False), problems)
    assert not problems, problems
    assert item['dest'] == dest and item['trust'] and item['mode'] == '0755' and item['build'] == 'cc'
    # Check the desktop link, including the frameworks. Never execute the output.
    subprocess.run(['clang', '-O2', '-Wall', '-Wextra', '-Werror', '-arch', item['arch'],
                    '-mmacosx-version-min=' + item['min_os'], *item['cflags'], *item['sources'],
                    *[w for f in item['frameworks'] for w in ('-framework', f)],
                    '-Wl,-no_adhoc_codesign', '-o', Path(work) / name], cwd=root, check=True)
    print('pen kit PASS: one enabled Aqua task, manifest, unsigned host link')
