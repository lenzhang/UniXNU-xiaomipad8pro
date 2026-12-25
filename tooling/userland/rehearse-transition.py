#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Rehearse an installed-stage -> full-stage update with the real on-tablet installer on a scratch root (no tablet, no root, no launchd).

  rehearse-transition.py --old STAGE --new STAGING [--rollback] [--installer INSTALL.SH] [--work DIR] [--json FILE]

STAGE is a copy of the installed staging directory, STAGING a `stage.py --live` output's staging directory (full-userland.py's
DIR/live/staging). install.sh --boot installs the old stage into a scratch root (test-stage.py's Rig: a root directory, launchctl and
logger stand-ins), then --live applies the new one the way apply-update.sh does, and --boot runs as in the next boot, with the
jobs that boot's launchd finds. --rollback goes back the same way with the new stage's installer (as a rollback archive does) and
boots the old stage. Checks, each one a failure when it does not hold: the scratch root equals the old manifest after the first
install and after the rollback, and the new manifest after the update (sha256, mode, links), every row a stage dropped is gone from
the root after the next boot, a second --live changes and restarts nothing, --check passes. Prints what launchd would have been told
(bootout/bootstrap/kickstart per job) and which jobs the next boot has more or fewer: the review list of the update.
What it cannot show: a real launchd, an Aqua login (the jobs that move into PianoMonitor.app are registered by piano-first-login), the
trust cache. Exit 0 = all checks hold.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import plistlib
import shutil
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('test_stage', HERE / 'test-stage.py')
ts = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ts)
stage_module = ts.stage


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


def boot(rig, installer=None):
    """The next boot: launchd loads the job files it finds (the view's only through the mounted App cryptex), then --boot runs."""
    loaded = set()
    for folder in ('/Library', stage_module.GPU_APP_LIBRARY):
        loaded |= {f'system/{path.stem}' for path in rig.root(f'{folder}/LaunchDaemons').glob('*.plist')}
        loaded |= {f'gui/0/{path.stem}' for path in rig.root(f'{folder}/LaunchAgents').glob('*.plist')
                   if 'LoginWindow' in str(plistlib.loads(path.read_bytes()).get('LimitLoadToSessionType'))}
    (rig.tmp / 'launchd/loaded').write_text('gui/0\n' + ''.join(f'{job}\n' for job in sorted(loaded)))
    return rig.run('--boot', installer)


def move(rig, source, target, installer, what):
    """Install TARGET over SOURCE and boot it: ([problem], launchd calls, dropped rows)."""
    problems = []
    shutil.rmtree(rig.tmp / 'stage')
    shutil.copytree(target, rig.tmp / 'stage')
    code, out = rig.run('--live', installer)
    calls = launchd_calls(rig)
    if code:
        problems.append(f'{what}: --live failed (rc {code}): {out[-400:]}')
    problems += [f'{what}: {d}: {w}' for d, w in root_problems(rig, target)]
    code, out = boot(rig)   # the target stage's own installer, as the boot job runs it
    if code:
        problems.append(f'{what}: the next boot\'s --boot failed (rc {code}): {out[-400:]}')
    problems += [f'{what}: after the next boot: {d}: {w}' for d, w in root_problems(rig, target)]
    old_rows, new_rows = manifest(source), manifest(target)
    dropped = sorted(d for d in old_rows if d not in new_rows)
    problems += [f'{what}: dropped row still on the root: {d}' for d in dropped if rig.root(d).exists() or rig.root(d).is_symlink()]
    code, out = rig.run('--live')
    if code or launchd_calls(rig):
        problems.append(f'{what}: a second --live is not a no-op (rc {code}, calls {launchd_calls(rig)})')
    code, out = rig.run('--check')
    if code:
        problems.append(f'{what}: --check fails: {out[-300:]}')
    return problems, calls, dropped


def rehearse(old, new, work, installer=None, rollback=False):
    problems = []
    rig = ts.Rig(work, '/bin/sh')
    point = '/System/Volumes/Preboot/Cryptexes/App/System/Library'
    ts.write(work / 'bin/mount', f'#!/bin/sh\necho "{stage_module.GPU_APP_LIBRARY} on {point} (bindfs, local, read-only, union)"\n', 0o755)
    shutil.rmtree(work / 'stage')
    shutil.copytree(old, work / 'stage')
    code, out = rig.run('--boot')
    if code:
        problems.append(f'the old stage does not install on the scratch root (rc {code}): {out[-300:]}')
    problems += [f'after the old install: {d}: {w}' for d, w in root_problems(rig, old)]
    boot(rig)
    loaded_before = rig.loaded()
    found, updates, dropped = move(rig, old, new, installer, 'update')
    problems += found
    loaded_after = rig.loaded()
    if rollback:
        problems += move(rig, new, old, new / 'install.sh', 'rollback')[0]
        if rig.loaded() != loaded_before:
            problems.append(f'rollback: the next boot loads other jobs than before the update: {sorted(rig.loaded() ^ loaded_before)}')
    return {'problems': problems, 'old_rows': len(manifest(old)), 'new_rows': len(manifest(new)), 'dropped_rows': dropped,
            'launchd_calls': updates, 'unloaded': sorted(loaded_before - loaded_after), 'newly_loaded': sorted(loaded_after - loaded_before),
            'still_loaded': len(loaded_before & loaded_after)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--old', type=Path, required=True)
    p.add_argument('--new', type=Path, required=True)
    p.add_argument('--installer', type=Path,
                   help='installer used on the target stage, for rolling back across a receipt-format change')
    p.add_argument('--rollback', action='store_true', help='then roll back with the new stage\'s installer, and boot the old stage')
    p.add_argument('--work', type=Path)
    p.add_argument('--json', type=Path)
    a = p.parse_args()
    with tempfile.TemporaryDirectory(prefix='transition-') as tmp:
        work = a.work or Path(tmp)
        work.mkdir(parents=True, exist_ok=True)
        result = rehearse(a.old.resolve(), a.new.resolve(), work, a.installer.resolve() if a.installer else None, a.rollback)
    print(f'old stage {result["old_rows"]} rows -> new stage {result["new_rows"]} rows; {len(result["dropped_rows"])} dropped, '
          f'{len(result["launchd_calls"])} launchd calls, {result["still_loaded"]} jobs stay loaded')
    for title, key in (('dropped rows', 'dropped_rows'), ('launchd calls', 'launchd_calls'), ('jobs the next boot no longer has', 'unloaded'), ('new jobs of the next boot', 'newly_loaded')):
        print(f'{title}:')
        for item in result[key]:
            print('  ' + item.replace(str(work), '<root>'))
    print('PASS' if not result['problems'] else 'FAIL:\n  ' + '\n  '.join(result['problems']))
    if a.json:
        a.json.write_text(json.dumps(result, indent=1, sort_keys=True) + '\n')
    return 1 if result['problems'] else 0


if __name__ == '__main__':
    sys.exit(main())
