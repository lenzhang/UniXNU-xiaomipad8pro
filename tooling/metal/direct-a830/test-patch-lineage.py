#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Lint: no NAM-line translator/bridge patch is silently dropped by the Direct line.

Every patch under the NAM-line patch folders (LINEAGE_DIRS) must be either
  - applied by build-air.sh (same basename, or the same diff content as an applied patch), or
  - listed in RETIRED.txt next to this script as `NAME | retired|pending | COMMIT | REASON`.
A patch that is neither fails the lint. `pending` entries pass but are printed as WARN
(dropped by the Direct line, still to be ported or retired with a reason).

Background (12-16): build-air.sh had dropped bridge-0010-core-image-kernel-libraries, which the
installed NAM line carried; CoreImage kernel libraries were refused and iconservicesagent's
CIGaussianBlur aborted, which wedged WindowServer on pad2 (S45).
"""
import hashlib
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
METAL = HERE.parent
LINEAGE_DIRS = [
    METAL / 'c179/bridge-inputs/patches',
    METAL / 'c179/adapter/bridge/patches',
    METAL / 'nam-ssbo-range/source/bridge-inputs/patches',
]
RETIRED = HERE / 'RETIRED.txt'
BUILD_AIR = HERE / 'build-air.sh'
STATUSES = {'retired', 'pending'}


def content_key(path):
    """Hash of the patch's target paths and +/- lines, independent of headers, index lines and timestamps."""
    h = hashlib.sha256()
    for line in path.read_text(errors='replace').splitlines():
        if line.startswith('+++ '):
            target = line[4:].split('\t')[0].strip()
            target = re.sub(r'^b/', '', target)
            h.update(b'F' + target.encode() + b'\n')
        elif line.startswith(('+', '-')) and not line.startswith(('---', '+++')):
            h.update(line.encode(errors='replace') + b'\n')
    return h.hexdigest()


def applied_patches():
    """The patch files build-air.sh applies, resolved the way the script resolves them."""
    script = BUILD_AIR.read_text()
    m = re.search(r'^patches=\((.*?)^\)', script, re.S | re.M)
    if not m:
        sys.exit('FAIL: no patches=( ... ) array in build-air.sh')
    names = re.findall(r'"([^"]+)"', m.group(1))
    for var in ('standalone_patch', 'ordered_attachment_patch'):
        v = re.search(r'^%s="([^"]+)"' % var, script, re.M)
        if v:
            names.append(v.group(1))
    lineage = str(METAL / 'nam-ssbo-range/source/bridge-inputs/patches')
    out = []
    for n in names:
        p = Path(n.replace('$here', str(HERE)).replace('$lineage', lineage))
        if not p.is_file():
            sys.exit(f'FAIL: build-air.sh names a patch that does not exist: {n}')
        out.append(p.resolve())
    return out


def load_retired():
    entries, errors = {}, []
    for no, raw in enumerate(RETIRED.read_text().splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        parts = [x.strip() for x in line.split('|')]
        if len(parts) != 4 or not all(parts):
            errors.append(f'RETIRED.txt:{no}: want `NAME | STATUS | COMMIT | REASON`, got: {raw}')
            continue
        name, status, commit, reason = parts
        if status not in STATUSES:
            errors.append(f'RETIRED.txt:{no}: status must be one of {sorted(STATUSES)}: {status}')
        if not re.fullmatch(r'[0-9a-f]{7,40}', commit):
            errors.append(f'RETIRED.txt:{no}: commit must be a git hash: {commit}')
        if name in entries:
            errors.append(f'RETIRED.txt:{no}: duplicate entry {name}')
        entries[name] = (status, commit, reason)
    return entries, errors


def main():
    applied = applied_patches()
    applied_names = {p.name for p in applied}
    applied_keys = {content_key(p) for p in applied}
    retired, errors = load_retired()

    lineage = sorted(p for d in LINEAGE_DIRS for p in d.glob('*.patch'))
    if not lineage:
        sys.exit('FAIL: no lineage patches found (wrong checkout?)')
    keys = {p: content_key(p) for p in lineage}
    listed_keys = {}
    for p in lineage:
        if p.name in retired:
            listed_keys[keys[p]] = p.name

    known_names = {p.name for p in lineage}
    for name in retired:
        if name not in known_names:
            errors.append(f'RETIRED.txt: stale entry {name} (no such lineage patch)')
        if name in applied_names:
            errors.append(f'RETIRED.txt: {name} is applied by build-air.sh and listed as {retired[name][0]}')

    dropped, pending = [], set()
    for p in lineage:
        rel = p.relative_to(METAL)
        if p.name in applied_names or keys[p] in applied_keys:
            continue
        name = p.name if p.name in retired else listed_keys.get(keys[p])
        if name is None:
            dropped.append(str(rel))
        elif retired[name][0] == 'pending':
            pending.add(name)

    for name in sorted(pending):
        print(f'WARN: pending (dropped by the Direct line, port or retire): {name} -- {retired[name][2]}')
    for e in errors:
        print(f'FAIL: {e}')
    for d in dropped:
        print(f'FAIL: dropped patch, neither applied by build-air.sh nor in RETIRED.txt: {d}')
    print(f'patch-lineage: {len(lineage)} lineage patches, {len(applied)} applied, '
          f'{len(retired)} RETIRED.txt entries ({len(pending)} pending), {len(dropped)} dropped, {len(errors)} errors')
    return 1 if dropped or errors else 0


if __name__ == '__main__':
    sys.exit(main())
