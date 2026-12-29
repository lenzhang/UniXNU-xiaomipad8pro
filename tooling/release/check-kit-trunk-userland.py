#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Does a staged userland kit carry the userland units of the integrated tip?

A release kit is staged in a freeze tree. Its own freshness gate (stage-step36p16.py) compares the carried
units with that tree's HEAD, so a unit changed or added only on the trunk reads "fresh" and ships as the old
bytes, or not at all. That happened to Step 3.6.74 and 3.6.75: piano-boot-quiet shipped as its 2026-12-09
copy (which still disables com.apple.duetexpertd: the Apps grid stayed empty) and piano-iconcache-sync was
never in a kit (the poisoned icon store stayed).

This check reads the kit's staging manifest and the tip's configs/userland.toml and FAILs on:
  STALE    a `build = "copy"` file whose staged sha256 is not the tip's source file (a property list is
           compared by content: the stager writes launchd jobs again through plistlib);
  MISSING  a default-on unit of the tip that has no row in the kit;
  ABSENT   a `build = "copy"` file of a unit the kit carries that has no row at its destination.
Built files (cc, script) cannot be compared by bytes: with the kit's source commit known, a unit whose
sources differ between that commit and the tip is listed as CHANGED (a FAIL only with --strict).
A finding is waived with --accept UNIT=REASON (printed with the result, never silent).

Exit 0: every compared unit matches or is accepted. Exit 1: findings. Exit 2: the inputs cannot be read.
"""
import argparse
import hashlib
import json
import plistlib
import subprocess
import sys
import tomllib
from pathlib import Path


def git(repo, *args, text=True):
    return subprocess.run(['git', '-C', str(repo), *args], capture_output=True, text=text)


def show(repo, rev, path):
    """The bytes of PATH at REV, or None when the tip has no such file."""
    result = git(repo, 'show', f'{rev}:{path}', text=False)
    return result.stdout if result.returncode == 0 else None


def staged_rows(manifest):
    """{dest: (unit, sha256, staged file)} and {unit: [dest]} of a staging manifest.tsv."""
    by_dest, by_unit = {}, {}
    folder = Path(manifest).parent
    for line in Path(manifest).read_text().splitlines():
        if not line.strip() or line.startswith('#'):
            continue
        cells = line.split('\t')
        if len(cells) < 9:
            raise ValueError(f'{manifest}: a row with {len(cells)} column(s): {line[:80]!r}')
        unit, checksum, staged, dest = cells[0], cells[6], cells[7], cells[8]
        by_dest[dest] = (unit, checksum, folder / staged)
        by_unit.setdefault(unit, []).append(dest)
    return by_dest, by_unit


def find_manifest(kit):
    """The staging manifest of KIT: the file itself, a staging folder, or a kit with one ul-*/live/staging."""
    kit = Path(kit)
    if kit.is_file():
        return kit
    if (kit / 'manifest.tsv').is_file():
        return kit / 'manifest.tsv'
    found = sorted(kit.glob('ul-*/live/staging/manifest.tsv'))
    if len(found) != 1:
        raise ValueError(f'{kit}: expected one ul-*/live/staging/manifest.tsv, found {len(found)}')
    return found[0]


def older_copy(repo, rev, path, checksum, limit=40):
    """The newest commit before REV's whose copy of PATH has CHECKSUM, as 'abbrev date', or ''."""
    log = git(repo, 'log', f'-{limit}', '--format=%h %cs', rev, '--', path)
    for entry in log.stdout.splitlines():
        commit = entry.split()[0]
        data = show(repo, commit, path)
        if data is not None and hashlib.sha256(data).hexdigest() == checksum:
            return entry
    return ''


def job_form(job):
    """A launchd job as the stager may write it: tooling/userland/stage.py (name_script) names an installed
    script directly when its shebang selects the interpreter the source job starts it with."""
    argv = job.get('ProgramArguments') if isinstance(job, dict) else None
    if isinstance(argv, list) and 'Program' not in job and len(argv) >= 2 and argv[0] in ('/bin/sh', '/bin/bash'):
        job = {**job, 'ProgramArguments': argv[1:]}
    return job


def same_plist(staged, data):
    """True when the staged file and the tip's bytes are the same property list: the stager writes a launchd job
    again through plistlib (and may name its script directly), so the bytes differ while the job does not."""
    try:
        return job_form(plistlib.loads(Path(staged).read_bytes())) == job_form(plistlib.loads(data))
    except Exception:  # noqa: BLE001 (plistlib raises several types; an unreadable file is not the same)
        return False


def unit_paths(unit):
    """The repository paths a unit is built from (sources and declared inputs)."""
    paths = []
    for f in unit.get('file', []):
        paths += ([f['source']] if 'source' in f else []) + list(f.get('sources', [])) + list(f.get('inputs', []))
    return sorted(set(paths))


def compare(repo, tip, by_dest, by_unit, source_head=None):
    """The findings: a list of (kind, unit, detail)."""
    text = show(repo, tip, 'configs/userland.toml')
    if text is None:
        raise ValueError(f'{tip}: no configs/userland.toml')
    findings = []
    manifest = tomllib.loads(text.decode())
    for unit in manifest.get('unit', []):
        name = unit['name']
        if unit.get('status') == 'planned':
            continue
        if name not in by_unit:
            if unit.get('default_on', False):
                findings.append(('MISSING', name, 'a default-on unit of the tip with no row in the kit'))
            continue
        built = False
        for f in unit.get('file', []):
            dest = f.get('dest')
            if dest and dest.startswith('@startup/'):
                root = manifest.get('startup_job_root')
                if not isinstance(root, str):
                    raise ValueError(f'{tip}: @startup/ needs a startup_job_root in configs/userland.toml')
                dest = root + dest[len('@startup'):]
            if f.get('build') != 'copy' or 'source' not in f or not dest:
                built = True
                continue
            data = show(repo, tip, f['source'])
            if data is None:
                findings.append(('STALE', name, f'{f["source"]}: the tip names it but has no such file'))
                continue
            want = hashlib.sha256(data).hexdigest()
            if dest not in by_dest:
                findings.append(('ABSENT', name, f'{dest}: no row in the kit (tip {f["source"]} {want[:12]})'))
                continue
            have = by_dest[dest][1]
            if have != want and not (dest.endswith('.plist') and same_plist(by_dest[dest][2], data)):
                old = older_copy(repo, tip, f['source'], have)
                findings.append(('STALE', name, f'{dest}: kit {have[:12]} is not the tip\'s {f["source"]} '
                                 f'{want[:12]}' + (f' (the kit holds the copy of {old})' if old else '')))
        for link in unit.get('link', []):
            dest = link.get('dest')
            if dest and dest not in by_dest:
                findings.append(('ABSENT', name, f'{dest}: no link row in the kit (-> {link.get("target")})'))
        if built and source_head:
            paths = unit_paths(unit)
            delta = git(repo, 'diff', '--name-only', source_head, tip, '--', *paths).stdout.split() if paths else []
            if delta:
                findings.append(('CHANGED', name, 'built from sources that differ between the kit\'s commit and '
                                 'the tip: ' + ', '.join(sorted(delta)[:6]) + (' ...' if len(delta) > 6 else '')))
    return findings


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('kit', type=Path, help='the kit folder, its staging folder, or the staging manifest.tsv')
    parser.add_argument('--tip', required=True, help='the integrated commit the release claims to be')
    parser.add_argument('--repo', type=Path, default=Path(__file__).resolve().parents[2],
                        help='a checkout that has the tip (default: this one)')
    parser.add_argument('--source-head', help='the commit the kit\'s built units come from '
                        '(default: source_head of the kit\'s manifest.json, when there is one)')
    parser.add_argument('--accept', action='append', default=[], metavar='UNIT=REASON',
                        help='waive the findings of one unit, with the reason')
    parser.add_argument('--strict', action='store_true', help='CHANGED built units fail too')
    parser.add_argument('--json', action='store_true', help='print the findings as JSON')
    args = parser.parse_args(argv)

    accepted = {}
    for spec in args.accept:
        unit, sep, reason = spec.partition('=')
        if not sep or not unit or not reason.strip():
            parser.error(f'--accept {spec!r}: UNIT=REASON')
        accepted[unit] = reason
    try:
        manifest = find_manifest(args.kit)
        by_dest, by_unit = staged_rows(manifest)
        if git(args.repo, 'rev-parse', '--verify', '--quiet', f'{args.tip}^{{commit}}').returncode != 0:
            raise ValueError(f'{args.tip}: not a commit of {args.repo}')
        source_head = args.source_head
        if not source_head and args.kit.is_dir() and (args.kit / 'manifest.json').is_file():
            source_head = json.loads((args.kit / 'manifest.json').read_text()).get('source_head')
        if source_head and git(args.repo, 'rev-parse', '--verify', '--quiet',
                               f'{source_head}^{{commit}}').returncode != 0:
            source_head = None
        findings = compare(args.repo, args.tip, by_dest, by_unit, source_head)
    except (OSError, ValueError) as error:
        print(f'check-kit-trunk-userland: {error}', file=sys.stderr)
        return 2

    failing = []
    for kind, unit, detail in findings:
        hard = kind != 'CHANGED' or args.strict
        waived = unit in accepted
        if hard and not waived:
            failing.append((kind, unit, detail))
    if args.json:
        print(json.dumps({'manifest': str(manifest), 'tip': args.tip, 'units_in_kit': len(by_unit),
                          'findings': [{'kind': k, 'unit': u, 'detail': d, 'accepted': accepted.get(u)}
                                       for k, u, d in findings],
                          'fail': len(failing)}, indent=1))
    else:
        for kind, unit, detail in findings:
            note = f' [accepted: {accepted[unit]}]' if unit in accepted else ''
            print(f'{kind} {unit}: {detail}{note}')
        unused = sorted(set(accepted) - {unit for _, unit, _ in findings})
        for unit in unused:
            print(f'NOTE --accept {unit}: no finding for this unit')
        verdict = 'FAIL' if failing else 'PASS'
        print(f'{verdict} kit userland against tip {args.tip[:12]}: {len(by_unit)} unit(s) in the kit, '
              f'{len(failing)} failing finding(s), {len(findings) - len(failing)} listed or accepted')
    return 1 if failing else 0


if __name__ == '__main__':
    sys.exit(main())
