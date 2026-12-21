#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Rehearse an installed-stage -> full-stage update with the real on-tablet installer on a scratch root (no tablet, no root, no launchd).

  rehearse-transition.py --old STAGE --new STAGING [--installer INSTALL.SH] [--work DIR] [--json FILE]

STAGE is a copy of the installed staging directory, STAGING a `stage.py --live` output's staging directory (full-userland.py's
DIR/live/staging). install.sh --boot installs the old stage into a scratch root (test-stage.py's Rig: a root directory, launchctl and
logger stand-ins), then --live applies the new one the way apply-update.sh does. Checks, each one a failure when it does not hold:
the scratch root equals the old manifest after the first install and the new manifest after the update (sha256, mode, links), every
row the new stage dropped is gone from the root, a second --live changes and restarts nothing, --check passes. Prints what launchd
would have been told (bootout/bootstrap/kickstart per job) and which jobs end up loaded or unloaded: the review list of the update.
What it cannot show: a real launchd, an Aqua login (the jobs that move into PianoMonitor.app are registered by piano-first-login), the
trust cache. Exit 0 = all checks hold.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import shutil
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('test_stage', HERE / 'test-stage.py')
ts = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ts)


def manifest(stage):
    out = {}
    for line in (stage / 'manifest.tsv').read_text().splitlines():
        if line and not line.startswith('#'):
            fields = line.split('\t')
            out[fields[8]] = fields
    return out


def root_problems(rig, stage):
    """[(dest, what)] where the scratch root differs from STAGE's manifest."""
    bad = []
    for dest, c in manifest(stage).items():
        path = rig.root(dest)
        if c[1] == 'link':
            if not path.is_symlink() or os.readlink(path) != (stage / c[7]).read_text().strip():
                bad.append((dest, 'link'))
        elif not path.is_file():
            bad.append((dest, 'missing'))
        elif hashlib.sha256(path.read_bytes()).hexdigest() != c[6]:
            bad.append((dest, 'sha256'))
        elif f'{path.stat().st_mode & 0o7777:04o}' != c[3]:
            bad.append((dest, f'mode {path.stat().st_mode & 0o7777:04o}, the manifest says {c[3]}'))
    return bad


def launchd_calls(rig):
    return [c for c in rig.calls if c.split()[0] in ('bootout', 'bootstrap', 'kickstart', 'kill')]


def rehearse(old, new, work, installer=None):
    problems = []
    rig = ts.Rig(work, '/bin/sh')

    def put(src):
        shutil.rmtree(work / 'stage')
        shutil.copytree(src, work / 'stage')
    put(old)
    code, out = rig.run('--boot')
    if code:
        problems.append(f'the old stage does not install on the scratch root (rc {code}): {out[-300:]}')
    bad = root_problems(rig, old)
    problems += [f'after the old install: {d}: {w}' for d, w in bad]
    loaded_before = rig.loaded()
    put(new)
    code, out = rig.run('--live', installer)
    updates = launchd_calls(rig)
    if code:
        problems.append(f'--live of the new stage failed (rc {code}): {out[-400:]}')
    problems += [f'after the update: {d}: {w}' for d, w in root_problems(rig, new)]
    old_rows, new_rows = manifest(old), manifest(new)
    dropped = sorted(d for d in old_rows if d not in new_rows)
    problems += [f'dropped row still on the root: {d}' for d in dropped if rig.root(d).exists() or rig.root(d).is_symlink()]
    loaded_after = rig.loaded()
    code, out = rig.run('--live', installer)
    if code or launchd_calls(rig):
        problems.append(f'a second --live is not a no-op (rc {code}, calls {launchd_calls(rig)})')
    code, out = rig.run('--check', installer)
    if code:
        problems.append(f'--check after the update fails: {out[-300:]}')
    return {'problems': problems, 'old_rows': len(old_rows), 'new_rows': len(new_rows), 'dropped_rows': dropped,
            'launchd_calls': updates, 'unloaded': sorted(loaded_before - loaded_after), 'newly_loaded': sorted(loaded_after - loaded_before),
            'still_loaded': len(loaded_before & loaded_after)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--old', type=Path, required=True)
    p.add_argument('--new', type=Path, required=True)
    p.add_argument('--installer', type=Path,
                   help='installer used on the target stage, for rolling back across a receipt-format change')
    p.add_argument('--work', type=Path)
    p.add_argument('--json', type=Path)
    a = p.parse_args()
    with tempfile.TemporaryDirectory(prefix='transition-') as tmp:
        work = a.work or Path(tmp)
        work.mkdir(parents=True, exist_ok=True)
        result = rehearse(a.old.resolve(), a.new.resolve(), work, a.installer.resolve() if a.installer else None)
    print(f'old stage {result["old_rows"]} rows -> new stage {result["new_rows"]} rows; {len(result["dropped_rows"])} dropped, '
          f'{len(result["launchd_calls"])} launchd calls, {result["still_loaded"]} jobs stay loaded')
    for title, key in (('dropped rows', 'dropped_rows'), ('launchd calls', 'launchd_calls'), ('jobs unloaded', 'unloaded'), ('jobs newly loaded', 'newly_loaded')):
        print(f'{title}:')
        for item in result[key]:
            print('  ' + item.replace(str(work), '<root>'))
    print('PASS' if not result['problems'] else 'FAIL:\n  ' + '\n  '.join(result['problems']))
    if a.json:
        a.json.write_text(json.dumps(result, indent=1, sort_keys=True) + '\n')
    return 1 if result['problems'] else 0


if __name__ == '__main__':
    sys.exit(main())
