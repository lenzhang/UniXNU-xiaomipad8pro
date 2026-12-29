#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The FULL userland of claude/next in one command, its canonical manifest, and the diff against a row-merged set.

Why: since r5u9r every daily userland set was an older package with rows replaced one by one (pad_userland.merge_stage), so no
exercised full build of the repository's userland existed. This builds all of configs/userland.toml (stage.py --live), carries the
installed addon units byte for byte, drops the installer's own row-merge unit (pad-install) on purpose, merges the new CDHashes
into the installed full trust cache's release module, and writes ONE canonical record that is a pure function of the commit and
of the two installed inputs. Nothing is written outside --out and this worktree's out/; no tablet, no mount, no network.

  full-userland.py build  --carry STAGE --installed-trust FILE --out DIR [--irlib FILE] [--exclude UNIT]... [--drop UNIT]...
                          [--carry-dest DEST]... [--carry-file DEST=FILE]... [--keep-loose-agents]
      DIR/live/{staging,userland-update.tar,kernel.macho.trustcache,live.json}   what stage.py --live writes
      DIR/full-userland.json                                                       the canonical record (rows, CDHashes, trust)
      DIR/manifest.canonical.tsv                                                   one line per row, sorted by destination
  full-userland.py verify --carry STAGE --installed-trust FILE --out DIR           build twice from clean build directories and
                                                                                   require byte-identical records and archives
  full-userland.py diff   --old STAGE [--old-trust FILE] --new DIR [--old-label L] [--old-commit REV] [--json FILE]
      the delta table: rows only in one set, rows whose bytes / CDHash / mode / owner / unit / on differ, and why
  full-userland.py record --new DIR                                                (re)write DIR/full-userland.json from DIR/live

STAGE is a copy of an installed staging directory (a package's stage/ or the tablet's /private/var/piano/userland); the commands
check it against its SHA256SUMS. docs/userland.md section 7.7 has the procedure and the risks.
"""
import argparse
import csv
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
D = HERE.parents[1]
sys.path.insert(0, str(D / 'tooling/persist'))
sys.path.insert(0, str(D / 'tooling/k27'))
sys.path.insert(0, str(D / 'tooling/adt'))
_spec = importlib.util.spec_from_file_location('stage', HERE / 'stage.py')
stage = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(stage)

FORMAT = 1
# The IRext + Flipper library PianoRemote carries (tooling/ir/build-irlib.py --full downloads unpinned artifacts, so the file itself is
# the pin): the 4,094,565-byte irlib.bin of the installed PianoRemote (r5u9r-b onward). A synthetic fixture (24 bytes) is refused.
IRLIB_SHA256 = '73d869280e2969d56cfef76250f8366297e563a874b3ecefa0787c8dabb1e969'
IRLIB_PATH = D / 'out/ir/irlib.bin'
DEFAULT_DROP = ('pad-install',)   # the installer's row-merge unit: rows added one at a time by pad_userland.merge_stage
ROW_FIELDS = ('unit', 'kind', 'on', 'mode', 'owner', 'group', 'sha256', 'staged', 'dest', 'label')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def read_rows(staging):
    """manifest.tsv of a staging directory as {dest.casefold(): row dict}; the directory is checked against its SHA256SUMS."""
    rows, files = stage.read_staging(staging)
    out = {}
    for fields in rows:
        row = dict(zip(ROW_FIELDS, fields))
        row['owner'] = f"{row.pop('owner')}:{row.pop('group')}"
        key = row['dest'].casefold()
        if key in out:
            raise SystemExit(f'{staging}: {row["dest"]} listed twice')
        out[key] = row
    return out, files


def split_trust(data):
    """[(uuid hex, [20-byte hash])] per module of a trust cache bundle."""
    count, = struct.unpack_from('<I', data)
    starts = list(struct.unpack_from(f'<{count}I', data, 4))
    modules = []
    for start in starts:
        version, ident, n = struct.unpack_from('<I16sI', data, start)
        if version != 2:
            raise SystemExit(f'trust cache module of version {version}, expected 2')
        modules.append((uuid.UUID(bytes=ident).hex, [data[start + 24 + 24 * k:start + 44 + 24 * k] for k in range(n)]))
    return modules


def trust_summary(data):
    modules = split_trust(data)
    allowed = {h for _, hashes in modules for h in hashes}
    return {'sha256': sha(data), 'modules': len(modules), 'module0_uuid': modules[0][0], 'module0_hashes': len(modules[0][1]),
            'unique_cdhashes': len(allowed), 'module_digests': [sha(struct.pack('<16sI', bytes.fromhex(u), len(h)) + b''.join(h))[:16]
                                                              for u, h in modules]}


def cdhashes_of(row_file, live_files):
    """Every CDHash the row's Mach-O is trusted by: {arch: hex} (a thin file: its one hash under 'thin')."""
    if row_file is None:
        return {}
    if row_file.get('slice_cdhashes'):
        return dict(sorted(row_file['slice_cdhashes'].items()))
    cd = row_file.get('cdhash')
    return {'thin': cd} if cd else {}


def canonical(live, installed_trust):
    """The deterministic record of a `stage.py --live` output directory LIVE (a Path) built against INSTALLED_TRUST (bytes)."""
    rows, files = read_rows(live / 'staging')
    report = json.loads((live / 'live.json').read_text())
    by_dest = {f['dest'].casefold(): f for f in report['files']}
    carried = {f['dest'].casefold(): f for f in (report.get('carry') or {}).get('files', [])}
    have = {h.hex() for _, hashes in split_trust(installed_trust) for h in hashes}
    added = set(report.get('trust', {}).get('added_cdhashes', []))
    out = []
    for key in sorted(rows):
        row = rows[key]
        is_carried = key in carried
        planned = None if is_carried else by_dest.get(key)
        origin = 'carried' if is_carried else 'built'
        cds = cdhashes_of(planned, by_dest)
        if is_carried and row['kind'] != 'link':   # carried Mach-Os keep their installed trust: the hash is read from the staged bytes
            cds = macho_hashes(row['dest'], files[row['staged']])
        status = {a: ('installed' if h in have else 'added' if h in added else 'untrusted') for a, h in cds.items()}
        out.append({**{k: row[k] for k in ('dest', 'unit', 'kind', 'on', 'mode', 'owner', 'sha256', 'staged', 'label')},
                    'origin': origin, 'cdhash': cds, 'trust': status})
    trust = None
    if (live / 'kernel.macho.trustcache').is_file():
        trust = (live / 'kernel.macho.trustcache').read_bytes()
    final = trust if trust is not None else installed_trust
    if report.get('desktop'):
        archive = live / 'userland-update.tar'
        if stage.common.sha(archive) != report['archive_sha256']:
            raise SystemExit(f'{archive}: differs from live.json')
        stage.verify_archive(archive, {h.hex() for h in stage.common.trust_hashes(final)},
                             manifest_sha=sha(files['manifest.tsv']))
    old_hashes = have
    new_hashes = {h.hex() for _, hashes in split_trust(final) for h in hashes}
    record = {
        'format': FORMAT, 'plan': 'configs/userland.toml', 'staging': report['staging'],
        'manifest_sha256': sha(files['manifest.tsv']), 'sums_sha256': sha((live / 'staging/SHA256SUMS').read_bytes()),
        'install_sh_sha256': sha(files['install.sh']), 'archive_sha256': report['archive_sha256'],
        'carry': {k: report['carry'][k] for k in ('from_manifest_sha256', 'from_sums_sha256', 'carried', 'replaced_by_plan',
                                                  'dropped', 'new_units', 'untrusted_as_installed', 'carried_dests', 'loose_agents_kept') if k in report['carry']}
        if report.get('carry') else None,
        'units': sorted({r['unit'] for r in out}), 'rows': out,
        'trust': {'installed': trust_summary(installed_trust), 'final': trust_summary(final),
                  'added': sorted(new_hashes - old_hashes), 'removed': sorted(old_hashes - new_hashes),
                  'untrusted_rows': sorted(f"{r['dest']} {a} {h}" for r in out for a, h in r['cdhash'].items()
                                           if r['trust'][a] == 'untrusted')},
    }
    return record


def write_record(live, out, installed_trust):
    record = canonical(live, installed_trust)
    text = json.dumps(record, indent=1, sort_keys=True) + '\n'
    (out / 'full-userland.json').write_text(text)
    with (out / 'manifest.canonical.tsv').open('w') as stream:
        w = csv.writer(stream, delimiter='\t', lineterminator='\n')
        w.writerow(['dest', 'unit', 'kind', 'on', 'mode', 'owner', 'sha256', 'cdhash', 'trust', 'origin'])
        for r in record['rows']:
            w.writerow([r['dest'], r['unit'], r['kind'], r['on'], r['mode'], r['owner'], r['sha256'],
                        ','.join(f'{a}:{h}' for a, h in r['cdhash'].items()) or '-',
                        ','.join(f'{a}:{s}' for a, s in r['trust'].items()) or '-', r['origin']])
    return record


def git(*args):
    return subprocess.run(['git', '--no-optional-locks', '-C', str(D), *args], check=True, capture_output=True, text=True).stdout


def source_state(allow_dirty):
    """The commit the build is a function of; a tracked file with local changes is refused (copy rows read the worktree)."""
    dirty = [line for line in git('status', '--porcelain', '--untracked-files=no').splitlines() if line.strip()]
    if dirty and not allow_dirty:
        raise SystemExit('the worktree has uncommitted changes to tracked files (copy rows and sources are read from it, so the build '
                         'would not be a function of the commit; commit them or pass --allow-dirty):\n  ' + '\n  '.join(dirty[:10]))
    return {'commit': git('rev-parse', 'HEAD').strip(), 'dirty': bool(dirty)}


def preflight_irlib(path, expect):
    """out/ir/irlib.bin is a build input of piano-remote-app that nothing in the repository can regenerate byte for byte."""
    if path is not None:
        path = Path(path)
        if not path.is_file() or path.is_symlink():
            raise SystemExit(f'--irlib {path}: not a regular file')
        if sha(path.read_bytes()) != expect:
            raise SystemExit(f'--irlib {path}: sha256 {sha(path.read_bytes())[:16]}, the pin says {expect[:16]}')
        IRLIB_PATH.parent.mkdir(parents=True, exist_ok=True)
        if not IRLIB_PATH.is_file() or IRLIB_PATH.read_bytes() != path.read_bytes():
            shutil.copyfile(path, IRLIB_PATH)
    if not IRLIB_PATH.is_file():
        raise SystemExit(f'{IRLIB_PATH}: absent. PianoRemote needs the IRext + Flipper library (tooling/ir/build-irlib.py --full '
                         'downloads unpinned artifacts: not reproducible); pass --irlib <the installed PianoRemote\'s irlib.bin> '
                         f'(sha256 {expect}) or --exclude piano-remote-app')
    if sha(IRLIB_PATH.read_bytes()) != expect:
        raise SystemExit(f'{IRLIB_PATH}: sha256 {sha(IRLIB_PATH.read_bytes())[:16]}, not the pinned {expect[:16]} '
                         f'({IRLIB_PATH.stat().st_size} bytes: a fixture stub from a test is not a shippable library)')


def carry_files(a):
    """--carry-file DEST=FILE as record rows: the destination and the replacement's sha256 (its path is not part of the record)."""
    rows = []
    for spec in getattr(a, 'carry_file', []):
        dest, eq, path = spec.partition('=')
        if not eq or not dest.startswith('/') or not Path(path).is_file():
            raise SystemExit(f'--carry-file {spec!r}: DEST=FILE with an absolute DEST and a regular FILE')
        rows.append({'dest': dest, 'sha256': sha(Path(path).read_bytes())})
    return sorted(rows, key=lambda r: r['dest'].casefold())


def run_stage(a, out):
    """stage.py --live into OUT/live (its build directory is OUT/build: a fresh OUT is a clean build). Returns the output text."""
    command = [sys.executable, '-I', str(HERE / 'stage.py'), '--live', str(out / 'live'), '--carry', str(a.carry),
               '--installed-trust', str(a.installed_trust), '--trust-rekey-release']
    installed = {r['unit'] for r in read_rows(a.carry)[0].values()}
    for unit in a.drop:
        if unit in installed:   # a carried staging without the row-merge unit has nothing to drop
            command += ['--drop', unit]
    for unit in a.exclude:
        command += ['--exclude', unit]
    for dest in getattr(a, 'carry_dest', []):
        command += ['--carry-dest', dest]
    for spec in getattr(a, 'carry_file', []):   # a carried plugin file replaced by a rebuilt one (the release NAM / Turnip rows)
        command += ['--carry-file', spec]
    if getattr(a, 'keep_loose_agents', False):
        command.append('--keep-loose-agents')
    result = subprocess.run(command, cwd=D, capture_output=True, text=True)
    (out / 'stage.log').write_text(result.stdout + result.stderr)
    if result.returncode:
        raise SystemExit(f'stage.py failed (rc {result.returncode}), {out / "stage.log"}:\n' + '\n'.join((result.stdout + result.stderr).splitlines()[-12:]))
    return result.stdout


def rehearse(a, out):
    """The GUARD of every build (r5u9z pad2 12-09 17:21: a --keep-loose-agents staging that stage.py accepted made the tablet's
    install.sh --live refuse 'passd policy: incomplete or invalid unit'): the carried (installed) staging -> this staging with the
    real install.sh on a scratch root (rehearse-transition.py). A staging the on-tablet installer refuses is never an output."""
    result = subprocess.run([sys.executable, '-I', str(HERE / 'rehearse-transition.py'), '--old', str(a.carry), '--new', str(out / 'live/staging'),
                             '--work', str(out / 'rehearse'), '--json', str(out / 'rehearse.json')], cwd=D, capture_output=True, text=True)
    (out / 'rehearse.log').write_text(result.stdout + result.stderr)
    if result.returncode:
        raise SystemExit(f'rehearse-transition.py failed (rc {result.returncode}): the installed staging -> this staging does not install, '
                         f'{out / "rehearse.log"}:\n' + '\n'.join((result.stdout + result.stderr).splitlines()[:12]))
    shutil.rmtree(out / 'rehearse', ignore_errors=True)


def build(a, out=None):
    out = Path(out or a.out).resolve()
    if out.exists() and any(out.iterdir()):
        raise SystemExit(f'{out}: not empty (a build starts from an empty directory)')
    state = source_state(a.allow_dirty)
    carry_files(a)   # a malformed --carry-file is refused before anything is built
    plan_units = {u['name'] for u in stage.load_manifest(D / 'configs/userland.toml')['units'] if not u['planned']}
    has_remote = 'piano-remote-app' in plan_units and 'piano-remote-app' not in a.exclude
    if has_remote:
        preflight_irlib(a.irlib, a.irlib_sha256)
    out.mkdir(parents=True, exist_ok=True)
    run_stage(a, out)
    rehearse(a, out)
    installed = Path(a.installed_trust).read_bytes()
    record = write_record(out / 'live', out, installed)
    record = {**record, **state, 'excluded': sorted(a.exclude), 'carry_dests': sorted(getattr(a, 'carry_dest', [])),
              'keep_loose_agents': bool(getattr(a, 'keep_loose_agents', False)), 'carry_files': carry_files(a),
              'toolchain_sha256': sha(stage.toolchain().encode()),
              'irlib_sha256': IRLIB_SHA256 if has_remote else None}
    (out / 'full-userland.json').write_text(json.dumps(record, indent=1, sort_keys=True) + '\n')
    print(f'{out / "full-userland.json"}: {len(record["rows"])} rows, {len(record["units"])} units, commit {state["commit"][:12]}, '
          f'archive {record["archive_sha256"][:16]}, trust {record["trust"]["final"]["sha256"][:16]} '
          f'(+{len(record["trust"]["added"])} CDHashes, -{len(record["trust"]["removed"])})')
    return record


def verify(a):
    """Two builds from two empty directories: the records, the staging trees, the archives and the trust caches must be identical."""
    out = Path(a.out).resolve()
    if out.exists() and any(out.iterdir()):
        raise SystemExit(f'{out}: not empty')
    first, second = build(a, out / 'a'), build(a, out / 'b')
    problems = []
    if first != second:
        keys = sorted(k for k in first if first[k] != second.get(k))
        problems.append('records differ in: ' + ', '.join(keys))
    for name in ('userland-update.tar', 'kernel.macho.trustcache', 'apply-update.sh'):
        pa, pb = out / 'a/live' / name, out / 'b/live' / name
        if pa.is_file() != pb.is_file() or (pa.is_file() and pa.read_bytes() != pb.read_bytes()):
            problems.append(f'{name} differs between the two builds')
    for line in subprocess.run(['diff', '-rq', str(out / 'a/live/staging'), str(out / 'b/live/staging')], capture_output=True, text=True).stdout.splitlines():
        problems.append(line)
    if problems:
        raise SystemExit('NOT DETERMINISTIC:\n  ' + '\n  '.join(problems))
    print(f'DETERMINISTIC: two clean builds of {first["commit"][:12]} give one record ({len(first["rows"])} rows), one archive '
          f'{first["archive_sha256"][:16]} and one trust cache {first["trust"]["final"]["sha256"][:16]}')
    return first


# ---------------------------------------------------------------- diff

HEADER_LINE = re.compile(rb'^\s*(#|//|/\*|\*|<!--|--)?\s*(SPDX-License-Identifier|Copyright)\b', re.I)


def strip_headers(data):
    return b'\n'.join(line for line in data.split(b'\n') if not HEADER_LINE.match(line))


def plist_pair(old, new):
    import plistlib
    try:
        return plistlib.loads(old), plistlib.loads(new)
    except Exception:
        return None


def macho_hashes(dest, data):
    """{arch: CDHash hex} of a Mach-O's bytes (a thin one under 'thin'), {} for anything else."""
    if data[:4] == stage.MACHO:
        return {'thin': stage.macho_cdhash(data)}
    if data[:4] in (b'\xca\xfe\xba\xbe', b'\xbe\xba\xfe\xca'):
        return dict(sorted(stage.fat_cdhashes(dest, data).items()))
    return {}


def history(paths, limit=120):
    """[(commit, unix time)] newest first of the commits touching PATHS (git pathspecs)."""
    out = git('log', f'-n{limit}', '--format=%H %ct', '--', *paths)
    return [(line.split()[0], int(line.split()[1])) for line in out.splitlines()]


def blob_at(commit, path):
    r = subprocess.run(['git', '--no-optional-locks', '-C', str(D), 'show', f'{commit}:{path}'], capture_output=True)
    return r.stdout if r.returncode == 0 else None


def day(t):
    import time
    return time.strftime('%m-%d %H:%M', time.gmtime(t))


def source_paths(f):
    return [*f.get('sources', []), *f.get('inputs', [])] if f else []


def old_origin(f, old_sha):
    """Where the old row's bytes sit in claude/next's history: a copy row's source blob whose sha256 is OLD_SHA ->
    (newest commit that still had them, the commit that changed them next) or None (never a blob of this path)."""
    if not f or f['build'] != 'copy':
        return None
    path = f['sources'][0]
    commits = history([path])
    for i, (commit, _) in enumerate(commits):
        blob = blob_at(commit, path)
        if blob is not None and sha(blob) == old_sha:
            return {'had': commit[:9], 'had_time': commits[i][1], 'changed_by': commits[i - 1][0][:9] if i else None,
                    'changed_time': commits[i - 1][1] if i else None}
    return None


def classify(old, new, plan_file, old_cd, new_cd):
    """(change, [differing fields], why) for one destination."""
    if old and not new:
        return 'only-old', [], None
    if new and not old:
        return 'only-new', [], None
    fields = [k for k in ('unit', 'kind', 'on', 'mode', 'owner', 'label', 'sha256') if old[k] != new[k]]
    if old_cd != new_cd and 'sha256' not in fields:
        fields.append('cdhash')
    return ('same' if not fields else 'differs'), fields, None


def why_differs(fields, old_bytes, new_bytes, plan_file, origin, base):
    notes = []
    if fields == ['unit']:
        return 'same bytes, the row moved to another unit'
    if fields == ['on']:
        return 'same bytes, the job-on flag differs'
    if 'sha256' in fields:
        is_macho = new_bytes[:4] in (stage.MACHO, b'\xca\xfe\xba\xbe')
        plists = plist_pair(old_bytes, new_bytes)
        if plists is not None:
            old_job, new_job = plists
            keys = sorted(k for k in old_job.keys() | new_job.keys() if old_job.get(k) != new_job.get(k))
            notes.append('plist content equal, serialization differs (the old stage re-dumped it)' if not keys
                         else 'plist keys differ: ' + ', '.join(keys))
        elif not is_macho and old_bytes is not None and strip_headers(old_bytes) == strip_headers(new_bytes):
            notes.append('SPDX/Copyright header lines only (relicense C3 0fb36708c)')
        elif not is_macho:
            notes.append('content changed')
        else:
            notes.append('Mach-O rebuilt (new CDHash)')
        if origin:
            notes.append(f'old bytes = {origin["had"]} ({day(origin["had_time"])})'
                         + (f', next changed by {origin["changed_by"]} ({day(origin["changed_time"])})' if origin['changed_by'] else ', still current'))
        elif plan_file and plan_file['build'] == 'copy':
            notes.append('old bytes are in no commit of the source path (built from another tree)')
        if plan_file and plan_file['build'] != 'copy' and base is not None:
            sure = sum(c[1] >= base[1] for c in history(source_paths(plan_file)))
            notes.append(f'{sure} commit(s) touch its sources at or after the old base package\'s latest possible time' if sure else
                         'NO commit touches its sources at or after the old base package: UNEXPLAINED (toolchain, or merged in from elsewhere)')
    for k in ('mode', 'owner', 'kind', 'label'):
        if k in fields:
            notes.append(f'{k} differs')
    return '; '.join(notes) or ', '.join(fields)


def moved_to(old, new_rows):
    name = old['dest'].rsplit('/', 1)[1].casefold()
    return [r['dest'] for k, r in new_rows.items() if k.rsplit('/', 1)[1] == name]


def diff(a):
    new = Path(a.new).resolve()
    staging = new / 'live/staging' if (new / 'live/staging').is_dir() else new / 'staging'
    old_rows, old_files = read_rows(a.old)
    new_rows, new_files = read_rows(staging)
    record = json.loads((new / 'full-userland.json').read_text())
    by_new = {r['dest'].casefold(): r for r in record['rows']}
    plan = stage.load_manifest(D / 'configs/userland.toml')
    pfile = {f['dest'].casefold(): f for u in plan['units'] if not u['planned'] for f in u['files']}
    changes, origins = [], {}
    for key in sorted(old_rows.keys() | new_rows.keys()):
        o, n = old_rows.get(key), new_rows.get(key)
        o_bytes = old_files[o['staged']] if o else None
        n_bytes = new_files[n['staged']] if n else None
        o_cd = macho_hashes((o or n)['dest'], o_bytes) if o and o['kind'] != 'link' else {}
        n_cd = by_new[key]['cdhash'] if n and key in by_new else {}
        kind, fields, _ = classify(o, n, pfile.get(key), o_cd, n_cd)
        if kind == 'same':
            continue
        change = {'dest': (o or n)['dest'], 'change': kind, 'fields': fields, 'old': o and {k: o[k] for k in ('unit', 'kind', 'on', 'mode', 'sha256')},
                  'new': n and {k: n[k] for k in ('unit', 'kind', 'on', 'mode', 'sha256')}, 'old_cdhash': o_cd, 'new_cdhash': n_cd,
                  'new_trust': by_new[key]['trust'] if n and key in by_new else {}, 'new_origin': by_new[key]['origin'] if n and key in by_new else None}
        if kind == 'differs' and 'sha256' in fields:
            origins[key] = old_origin(pfile.get(key), o['sha256'])
        changes.append((key, change, o_bytes, n_bytes))
    # The old set is a base package with rows merged in later: the copy rows whose old bytes were superseded by a later commit bound the
    # base's era from above (the base cannot be newer than the commit that changed them); rows whose old bytes are still current were
    # merged in from a newer commit (pmset script/plist, Turnip, ...).
    highs = [x['changed_time'] for x in origins.values() if x and x['changed_time']]
    merged_later = sorted(k for k, x in origins.items() if x and not x['changed_by'])
    if a.old_commit:
        base = int(git('show', '-s', '--format=%ct', a.old_commit).strip())
        base = (base, base)
    else:
        base = (min(highs), min(highs)) if highs else None
    out = []
    for key, change, o_bytes, n_bytes in changes:
        if change['change'] == 'differs':
            change['why'] = why_differs(change['fields'], o_bytes, n_bytes, pfile.get(key), origins.get(key), base)
        elif change['change'] == 'only-old':
            where = moved_to(old_rows[key], new_rows)
            if where:
                change['why'] = 'moved: the same file name is now ' + ', '.join(where)
            elif old_rows[key]['unit'] == 'pad-install':
                change['why'] = 'row-merge row (unit pad-install) with no recipe in configs/userland.toml: the full build drops it'
            else:
                change['why'] = 'no row of the plan or of a carried addon has this destination'
        else:
            f = pfile.get(key)
            commits = history(source_paths(f), limit=1) if f else []
            change['why'] = f'new in the plan (unit {new_rows[key]["unit"]})' + (f'; sources last changed {day(commits[0][1])}' if commits else '')
        out.append(change)
    report = {'old': str(a.old), 'old_label': a.old_label, 'new': str(new), 'commit': record.get('commit'),
              'old_base_latest': base and day(base[1]), 'old_rows_merged_from_newer_commits': merged_later, 'old_rows': len(old_rows), 'new_rows': len(new_rows),
              'identical_rows': len(old_rows.keys() & new_rows.keys()) - sum(c['change'] == 'differs' for c in out),
              'changes': out, 'trust': None}
    if a.old_trust:
        old_t = Path(a.old_trust).read_bytes()
        final = new / 'live/kernel.macho.trustcache'
        new_t = final.read_bytes() if final.is_file() else Path(a.installed_trust).read_bytes()
        have = {h for _, hs in split_trust(old_t) for h in hs}
        want = {h for _, hs in split_trust(new_t) for h in hs}
        report['trust'] = {'old': trust_summary(old_t), 'new': trust_summary(new_t), 'added': sorted(h.hex() for h in want - have),
                           'removed': sorted(h.hex() for h in have - want)}
    return report


def render(report):
    changes = report['changes']
    lines = [f'# Userland delta: {report["old_label"]} -> full claude/next build {str(report["commit"])[:12]}', '',
             f'old set {report["old_rows"]} rows, new set {report["new_rows"]} rows, identical {report["identical_rows"]}'
             f'; the old base package is no newer than {report["old_base_latest"]} (UTC), '
             f'{len(report["old_rows_merged_from_newer_commits"])} old row(s) were merged in from newer commits', '']
    for kind, title in (('only-old', 'Rows only in the old set (lost by the full build)'), ('only-new', 'Rows only in the full build'),
                        ('differs', 'Rows in both with different content, mode, owner, unit or trust')):
        rows = [c for c in changes if c['change'] == kind]
        lines += [f'## {title}: {len(rows)}', '', '| destination | old | new | differs | why |', '|---|---|---|---|---|']
        for c in rows:
            o = c['old'] and f'{c["old"]["unit"]} {c["old"]["sha256"][:10]}'
            n = c['new'] and f'{c["new"]["unit"]} {c["new"]["sha256"][:10]}'
            lines.append(f'| `{c["dest"]}` | {o or "-"} | {n or "-"} | {", ".join(c["fields"]) or "-"} | {c["why"]} |')
        lines.append('')
    if report['trust']:
        t = report['trust']
        lines += ['## Trust cache', '', f'old {t["old"]["sha256"][:12]} ({t["old"]["modules"]} modules, {t["old"]["unique_cdhashes"]} CDHashes), '
                  f'new {t["new"]["sha256"][:12]} ({t["new"]["modules"]} modules, {t["new"]["unique_cdhashes"]} CDHashes); '
                  f'added {len(t["added"])}, removed {len(t["removed"])}', '']
    return '\n'.join(lines) + '\n'


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='cmd', required=True)
    for name in ('build', 'verify'):
        s = sub.add_parser(name)
        s.add_argument('--carry', type=Path, required=True)
        s.add_argument('--installed-trust', type=Path, required=True)
        s.add_argument('--out', type=Path, required=True)
        s.add_argument('--irlib', type=Path)
        s.add_argument('--irlib-sha256', default=IRLIB_SHA256)
        s.add_argument('--exclude', action='append', default=[])
        s.add_argument('--drop', action='append', default=list(DEFAULT_DROP))
        s.add_argument('--carry-dest', action='append', default=[], metavar='DEST',
                       help='carry this installed row byte for byte (e.g. a hand-deployed row of the dropped pad-install unit)')
        s.add_argument('--carry-file', action='append', default=[], metavar='DEST=FILE',
                       help="replace one carried plugin or Piano Monitor bundle file (stage.py --carry-file)")
        s.add_argument('--keep-loose-agents', action='store_true',
                       help='coexistence layout: keep the installed loose Aqua agents on, the bundled copies off')
        s.add_argument('--allow-dirty', action='store_true')
    s = sub.add_parser('diff')
    s.add_argument('--old', type=Path, required=True)
    s.add_argument('--old-trust', type=Path)
    s.add_argument('--installed-trust', type=Path)
    s.add_argument('--new', type=Path, required=True)
    s.add_argument('--old-label', default='old set')
    s.add_argument('--old-commit')
    s.add_argument('--json', type=Path)
    s.add_argument('--md', type=Path)
    s = sub.add_parser('record')
    s.add_argument('--new', type=Path, required=True)
    s.add_argument('--installed-trust', type=Path, required=True)
    a = p.parse_args()
    if a.cmd == 'build':
        build(a)
    elif a.cmd == 'verify':
        verify(a)
    elif a.cmd == 'record':
        write_record(a.new / 'live', a.new, a.installed_trust.read_bytes())
    else:
        report = diff(a)
        text = render(report)
        if a.json:
            a.json.write_text(json.dumps(report, indent=1, sort_keys=True) + '\n')
        if a.md:
            a.md.write_text(text)
        print(text)
    return 0


if __name__ == '__main__':
    sys.exit(main())
