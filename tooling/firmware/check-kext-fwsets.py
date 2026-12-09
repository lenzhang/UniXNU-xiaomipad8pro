#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Refuse a kext's generated PianoFwSets.c unless it is exactly what firmware/known-sets generates.

    check-kext-fwsets.py GEN_DIR [GEN_DIR ...]

Every kext that consults the firmware known sets (boot arg piano-fwset) compiles a generated PianoFwSets.c
(tooling/firmware/make-fwset-header.py). Only the real sets may reach a kext: firmware/known-sets, os3.0.303 and
os4.0.5 today. A host-test fixture set must not. The Power suite's "shift" fixture moves every PD-class MCA property
id up one: selected with piano-fwset=shift on a real unit, a kext carrying it would put shifted ids on the charger
firmware's wire, writes included, and the stock firmware maps them to other properties (the 11-24 MiPPS 100 mA
lesson). The audio suite's fixtures go further: a "test" set, and an os3.0.303 stand-in with one row instead of
the real set's 88, so a set's NAME is no proof that its rows are the real set's.

Each GEN_DIR must hold the PianoFwSets.h and PianoFwSets.c that a fresh generation from firmware/known-sets alone
writes, byte for byte. Anything else fails: a fixture set (named in the failure), a fixture standing in for a real
set's name, a missing real set, a stale or an edited table, a missing file. Host tests keep their fixtures: they
generate their tables into their own build directories and never pass them here or to a kext.

tooling/k27/build-native-kext.py runs this on every PianoFwSets.c it is given, and each kext build wrapper runs it
right after generating the kext's tables. Exit status: 0 when every directory passes, 1 when one fails, 2 on misuse.
"""
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve()
GENERATOR = HERE.with_name('make-fwset-header.py')
SETS_DIR = HERE.parents[2] / 'firmware' / 'known-sets'
FILES = ('PianoFwSets.h', 'PianoFwSets.c')
#   static const PianoFwSet piano_fwset_os3_0_303 = {
#       "os3.0.303", "os3", "OS3.0.303.0.WPYCNXM", ...
SET = re.compile(r'static const PianoFwSet piano_fwset_\w+ = \{\s*"([^"]*)", "([^"]*)",')


def real_sets():
    """{id: short name} of firmware/known-sets/*.json."""
    sets = {}
    for path in sorted(SETS_DIR.glob('*.json')):
        data = json.loads(path.read_text())
        sets[data['id']] = data.get('short_name', data['id'])
    return sets


def sets_in(source):
    """[(id, short name)] of the PianoFwSet definitions of a generated PianoFwSets.c."""
    return SET.findall(source)


def reference():
    """{file name: bytes} of what the generator writes from firmware/known-sets alone."""
    with tempfile.TemporaryDirectory(prefix='fwset-reference-') as tmp:
        made = subprocess.run([sys.executable, str(GENERATOR), '--out-dir', tmp], capture_output=True, text=True)
        if made.returncode:
            raise SystemExit('check-kext-fwsets: make-fwset-header.py failed over firmware/known-sets: '
                             + (made.stdout + made.stderr).strip()[-400:])
        return {name: (Path(tmp) / name).read_bytes() for name in FILES}


def quoted(names):
    return ', '.join(f'"{name}"' for name in names)


def problem(directory, want, real):
    """None when GEN_DIR is the known-sets generation; else the one line that says why it is not."""
    have = {}
    for name in FILES:
        path = Path(directory) / name
        if not path.is_file():
            return f'{path} is missing: generate the kext\'s tables with {GENERATOR.name} --out-dir {directory}'
        have[name] = path.read_bytes()
    if have == want:
        return None
    where = Path(directory) / 'PianoFwSets.c'
    found = sets_in(have['PianoFwSets.c'].decode('utf-8', errors='replace'))
    foreign = [set_id or short for set_id, short in found if set_id not in real]
    if foreign:
        return (f'{where} carries a set that is not a real known set: {quoted(foreign)}. A kext may embed only '
                f'firmware/known-sets ({quoted(real)}); host-test fixture sets stay with the host tests')
    present = [set_id for set_id, _ in found]
    if sorted(present) != sorted(real):
        return (f'{where} does not carry every real known set: it holds {quoted(present)}, firmware/known-sets holds '
                f'{quoted(real)}; regenerate it')
    return (f'{where} is not what firmware/known-sets generates although it names the real sets: a fixture standing in '
            f'for a real set, or a stale or an edited table; regenerate it with {GENERATOR.name} --out-dir {directory} '
            f'and no --sets')


def main(argv):
    if not argv:
        print(f'usage: check-kext-fwsets.py GEN_DIR [GEN_DIR ...]   (each: a kext\'s generated PianoFwSets.h/.c)',
              file=sys.stderr)
        return 2
    real = real_sets()
    want = reference()
    failed = 0
    for directory in argv:
        issue = problem(directory, want, real)
        if issue:
            print(f'check-kext-fwsets: FAIL {issue}', file=sys.stderr)
            failed += 1
        else:
            print(f'check-kext-fwsets: ok {directory}: the known sets {quoted(real)}, nothing else')
    print(f'check-kext-fwsets: {len(argv) - failed} of {len(argv)} kext table directories ok, {failed} refused')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
