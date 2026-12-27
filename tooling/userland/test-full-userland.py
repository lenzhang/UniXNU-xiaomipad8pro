#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests of tooling/userland/full-userland.py (the full claude/next userland in one command).

Always (seconds, nothing outside a temporary directory is written):
  1. refusals   a fixture irlib.bin stub / a wrong pin / an absent library; a dirty worktree
  2. classify   header-only text, plist serialization, unit moves, Mach-O slices, the trust summary
  3. record     the canonical record of a hand-made `stage.py --live` output: sorted rows, CDHash trust status, nothing removed
  1b. carry-file --carry-file DEST=FILE reaches stage.py (the release NAM / Turnip rows of a carried plugin), its sha256 is in the
                record, a malformed spec is refused
Only with the installed inputs (the GUARD, minutes: two clean builds of every unit):
  4. build      full-userland.py verify: two builds from empty directories give one record, one archive, one trust cache;
                every row's sha256 is its staged file's; every Mach-O row is trusted or listed; the trust cache drops nothing
                FULL_USERLAND_CARRY=<a copy of an installed staging directory> FULL_USERLAND_TRUST=<its ESP's kernel.macho.trustcache>
                [FULL_USERLAND_IRLIB=<irlib.bin>] python3 tooling/userland/test-full-userland.py

  python3 tooling/userland/test-full-userland.py
"""
import hashlib
import importlib.util
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('full_userland', HERE / 'full-userland.py')
fu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fu)

failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


def refused(fn, *args, match='', **kw):
    try:
        fn(*args, **kw)
    except SystemExit as e:
        return match in str(e)
    return False


def trust_cache(hash_lists, first_uuid=b'\x07' * 16):
    modules = [struct.pack('<I16sI', 2, first_uuid if i == 0 else bytes([i + 1]) * 16, len(hs)) + b''.join(h + bytes([2, 0, 0, 0]) for h in sorted(hs))
               for i, hs in enumerate(hash_lists)]
    offsets, cursor = [], 4 + 4 * len(modules)
    for m in modules:
        offsets.append(cursor)
        cursor += len(m)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def refusal_tests(tmp):
    print('1. refusals')
    saved = fu.IRLIB_PATH
    try:
        fu.IRLIB_PATH = tmp / 'out/ir/irlib.bin'
        real = b'library' * 1000
        pin = hashlib.sha256(real).hexdigest()
        check(refused(fu.preflight_irlib, None, pin, match='absent'), 'no irlib.bin: refused, and the message names --irlib and --exclude')
        stub = tmp / 'stub.bin'
        stub.write_bytes(b'synthetic irlib fixture.\n')
        check(refused(fu.preflight_irlib, stub, pin, match='the pin says'), 'the 24-byte fixture stub is not the pinned library')
        good = tmp / 'good.bin'
        good.write_bytes(real)
        fu.preflight_irlib(good, pin)
        check(fu.IRLIB_PATH.read_bytes() == real, 'the pinned library is installed to out/ir/irlib.bin')
        fu.IRLIB_PATH.write_bytes(b'stub')
        check(refused(fu.preflight_irlib, None, pin, match='not the pinned'), 'a stub left in out/ir is refused')
    finally:
        fu.IRLIB_PATH = saved
    repo = tmp / 'repo'
    repo.mkdir()
    # -C sets the working directory, but an exported GIT_DIR still selects the caller's refs.
    env = dict(PATH=os.environ['PATH'], HOME=str(tmp), GIT_CONFIG_NOSYSTEM='1',
               GIT_CEILING_DIRECTORIES=str(tmp.resolve()), GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t',
               GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@t')
    (repo / 'f.txt').write_text('one\n')
    for cmd in (['init', '-q'], ['add', '-A'], ['commit', '-qm', 'one']):
        subprocess.run(['git', '-C', repo, *cmd], check=True, env=env, capture_output=True)
    # source_state also launches Git, using its process environment.
    with patch.dict(os.environ, env, clear=True), patch.object(fu, 'D', repo):
        check(fu.source_state(False)['dirty'] is False, 'a clean tree gives its commit')
        (repo / 'f.txt').write_text('two\n')
        check(refused(fu.source_state, False, match='uncommitted'), 'a tracked file with local changes: refused (copy rows read the worktree)')
        check(fu.source_state(True)['dirty'] is True, '--allow-dirty records that the tree was dirty')


def classify_tests(tmp):
    print('2. classify')
    a = b'#!/bin/sh\n# SPDX-License-Identifier: GPL-2.0-only\n# Copyright (c) 2026\necho hi\n'
    b = b'#!/bin/sh\n# SPDX-License-Identifier: GPL-2.0-or-later\n# Copyright (c) 2026, Leo Zhang\necho hi\n'
    check(fu.strip_headers(a) == fu.strip_headers(b) and a != b, 'two relicensed copies differ in header lines only')
    check(fu.strip_headers(a) != fu.strip_headers(b + b'echo more\n'), 'a changed body is not header-only')
    old = plistlib.dumps({'Label': 'x', 'RunAtLoad': True})
    new = b'<?xml version="1.0"?><plist version="1.0"><dict><key>RunAtLoad</key><true/><key>Label</key><string>x</string></dict></plist>'
    pair = fu.plist_pair(old, new)
    check(pair is not None and pair[0] == pair[1], 'a re-serialized plist parses equal')
    check(fu.plist_pair(b'not a plist', new) is None, 'a non-plist is not compared as one')
    why = fu.why_differs(['unit'], None, None, None, None, None)
    check('another unit' in why, 'a unit move with the same bytes says so')
    row = {'unit': 'u', 'kind': 'file', 'on': '1', 'mode': '0755', 'owner': 'root:wheel', 'label': '-', 'sha256': 'a' * 64}
    check(fu.classify(row, row, None, {}, {})[0] == 'same', 'identical rows are the same')
    check(fu.classify(row, {**row, 'on': '0'}, None, {}, {}) == ('differs', ['on'], None), 'an on-flag difference is named')
    check(fu.classify(row, row, None, {'thin': 'aa'}, {'thin': 'bb'}) == ('differs', ['cdhash'], None), 'a CDHash difference with the same sha256 is named')
    check(fu.classify(row, None, None, {}, {})[0] == 'only-old' and fu.classify(None, row, None, {}, {})[0] == 'only-new', 'rows in one set only')
    t = trust_cache([[b'\x01' * 20], [b'\x02' * 20, b'\x03' * 20]])
    s = fu.trust_summary(t)
    check(s['modules'] == 2 and s['unique_cdhashes'] == 3 and s['module0_hashes'] == 1, 'the trust summary counts modules and CDHashes')


def record_tests(tmp):
    print('3. record')
    live = tmp / 'live'
    staging = live / 'staging'
    (staging / 'files/u').mkdir(parents=True)
    macho = b'\xcf\xfa\xed\xfe' + b'\0' * 28
    files = {'install.sh': b'#!/bin/sh\n', 'files/u/tool': b'plain\n', 'files/u/aaa.plist': b'<plist/>'}
    for name, data in files.items():
        (staging / name).write_bytes(data)
    sha = lambda d: hashlib.sha256(d).hexdigest()
    rows = [('u', 'file', '1', '0755', 'root', 'wheel', sha(files['files/u/tool']), 'files/u/tool', '/usr/local/bin/tool', '-'),
            ('u', 'file', '1', '0644', 'root', 'wheel', sha(files['files/u/aaa.plist']), 'files/u/aaa.plist', '/Library/x/aaa.plist', '-')]
    manifest = '# header\n' + ''.join('\t'.join(r) + '\n' for r in rows)
    (staging / 'manifest.tsv').write_text(manifest)
    sums = {**{k: sha(v) for k, v in files.items()}, 'manifest.tsv': sha(manifest.encode())}
    (staging / 'SHA256SUMS').write_text(''.join(f'{v}  {k}\n' for k, v in sorted(sums.items())))
    cd = 'ab' * 20
    (live / 'live.json').write_text(json.dumps({'staging': '/private/var/piano/userland', 'archive_sha256': 'c' * 64, 'carry': None,
                                                 'files': [{'dest': '/usr/local/bin/tool', 'cdhash': cd}, {'dest': '/Library/x/aaa.plist', 'cdhash': None}],
                                                 'trust': {'added_cdhashes': [cd]}}))
    installed = trust_cache([[b'\x01' * 20]] * 3)
    final = trust_cache([[b'\x01' * 20, bytes.fromhex(cd)]] + [[b'\x01' * 20]] * 2)
    (live / 'kernel.macho.trustcache').write_bytes(final)
    record = fu.canonical(live, installed)
    check([r['dest'] for r in record['rows']] == ['/Library/x/aaa.plist', '/usr/local/bin/tool'], 'rows are sorted by destination')
    tool = record['rows'][1]
    check(tool['cdhash'] == {'thin': cd} and tool['trust'] == {'thin': 'added'}, 'a new Mach-O CDHash is "added"')
    check(record['trust']['added'] == [cd] and record['trust']['removed'] == [], 'the trust cache adds the CDHash and removes nothing')
    check(fu.canonical(live, installed) == record, 'the record is a pure function of its inputs')
    (live / 'kernel.macho.trustcache').write_bytes(trust_cache([[b'\x09' * 20]] * 3))
    check(fu.canonical(live, installed)['trust']['removed'] == [('01' * 20)], 'a trust cache that drops a CDHash shows it as removed')


def carry_file_tests(tmp):
    print('1b. carry-file')
    import argparse
    nam = tmp / 'NativeAdrenoMetal'
    nam.write_bytes(b'\xcf\xfa\xed\xfe rebuilt plugin')
    dest = '/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal'
    a = argparse.Namespace(carry=tmp / 'carry', installed_trust=tmp / 'trust', exclude=[], drop=[], carry_dest=[], keep_loose_agents=False,
                           carry_file=[f'{dest}={nam}'])
    seen = []
    saved_run, saved_rows = fu.subprocess.run, fu.read_rows
    try:
        fu.subprocess.run = lambda cmd, **kw: seen.append(cmd) or subprocess.CompletedProcess(cmd, 0, 'ok\n', '')
        fu.read_rows = lambda staging: ({}, {})
        (tmp / 'out').mkdir()
        fu.run_stage(a, tmp / 'out')
    finally:
        fu.subprocess.run, fu.read_rows = saved_run, saved_rows
    cmd = seen[0] if seen else []
    pairs = list(zip(cmd, cmd[1:]))
    check(('--carry-file', f'{dest}={nam}') in pairs, 'stage.py is run with --carry-file DEST=FILE')
    check(fu.carry_files(a) == [{'dest': dest, 'sha256': hashlib.sha256(nam.read_bytes()).hexdigest()}],
          "the record names the replaced destination and the new file's sha256")
    for bad in ('relative/path=' + str(nam), dest, f'{dest}={tmp / "absent"}'):
        a.carry_file = [bad]
        check(refused(fu.carry_files, a, match='--carry-file'), f'--carry-file {bad[-24:]!r}: refused')


def build_tests(tmp):
    carry, trust = os.environ.get('FULL_USERLAND_CARRY'), os.environ.get('FULL_USERLAND_TRUST')
    print('4. build (the GUARD)')
    if not carry or not trust:
        print('  SKIP  FULL_USERLAND_CARRY / FULL_USERLAND_TRUST not set: the two-clean-builds check needs the installed inputs')
        return
    import argparse
    a = argparse.Namespace(carry=Path(carry), installed_trust=Path(trust), out=tmp / 'v', irlib=Path(os.environ['FULL_USERLAND_IRLIB'])
                           if os.environ.get('FULL_USERLAND_IRLIB') else None, irlib_sha256=fu.IRLIB_SHA256, exclude=[], drop=list(fu.DEFAULT_DROP),
                           allow_dirty=False)
    try:
        record = fu.verify(a)
    except SystemExit as e:
        check(False, f'verify: {e}')
        return
    check(True, f'two clean builds of {record["commit"][:12]} give one record, one archive, one trust cache')
    staging = tmp / 'v/a/live/staging'
    bad = [r['dest'] for r in record['rows'] if hashlib.sha256((staging / r['staged']).read_bytes()).hexdigest() != r['sha256']]
    check(not bad, 'every row\'s sha256 is its staged file\'s')
    untrusted = [x for x in record['trust']['untrusted_rows']]
    carried_ok = set((record['carry'] or {}).get('untrusted_as_installed', []))
    check(all(x.split(' ')[0] in carried_ok for x in untrusted), 'every Mach-O row is in the trust cache, or is a carried one that is untrusted as installed')
    check(record['trust']['removed'] == [], 'the trust cache drops no CDHash')
    check(record['trust']['final']['modules'] == record['trust']['installed']['modules'], 'the module count is unchanged')
    check(record['rows'] == sorted(record['rows'], key=lambda r: r['dest'].casefold()), 'the record lists rows sorted by destination')
    # the update, rehearsed with the real install.sh on a scratch root: old stage installed, then the full stage --live
    tspec = importlib.util.spec_from_file_location('rehearse_transition', HERE / 'rehearse-transition.py')
    rt = importlib.util.module_from_spec(tspec)
    tspec.loader.exec_module(rt)
    (tmp / 'rig').mkdir()
    result = rt.rehearse(Path(carry).resolve(), staging, tmp / 'rig')
    check(not result['problems'], 'install.sh --live: the installed stage becomes the full stage on a scratch root (state = manifest, dropped rows gone, '
          'a second run a no-op, --check passes)' + ('' if not result['problems'] else ': ' + '; '.join(result['problems'])[:300]))
    # a second diff against itself is empty
    rep = fu.diff(argparse_ns(old=staging, new=tmp / 'v/a', old_trust=None, installed_trust=Path(trust), old_label='self', old_commit=None))
    check(not rep['changes'], 'a build diffed against its own staging has no change')


def argparse_ns(**kw):
    import argparse
    return argparse.Namespace(**kw)


def main():
    env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
    with patch.dict(os.environ, env, clear=True), tempfile.TemporaryDirectory(prefix='full-userland-test-') as tmp:
        tmp = Path(tmp)
        for name, fn in (('r', refusal_tests), ('cf', carry_file_tests), ('c', classify_tests), ('rec', record_tests), ('b', build_tests)):
            (tmp / name).mkdir()
            fn(tmp / name)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
