#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Verify the ordered kernel patches and stage a pinned, private XNU checkout."""

import argparse
import hashlib
import importlib
import json
import os
from collections import Counter
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'repro'))
inputs = importlib.import_module('k27-inputs')
REPO = inputs.REPO

GIT_ENV = {key: value for key, value in os.environ.items() if not key.startswith('GIT_')}
GIT_ENV.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM='1', GIT_NO_REPLACE_OBJECTS='1')
GIT = ['git', '-c', 'core.hooksPath=/dev/null', '-c', 'commit.gpgsign=false',
       '-c', 'am.threeWay=false', '-c', 'core.autocrlf=false',
       '-c', 'user.name=UniXNU-piano', '-c', 'user.email=build@piano.invalid']


def git(repo, *args, capture=False):
    return subprocess.run([*GIT, '-C', str(repo), *args], env=GIT_ENV, check=True,
                          stdout=subprocess.PIPE if capture else None).stdout


def revision(repo, name):
    return git(repo, 'rev-parse', '--verify', name, capture=True).decode().strip()


def tree_sha256(repo, commit):
    """Hash Git paths, modes and blob bytes independently of Git's object IDs."""
    listing = git(repo, 'ls-tree', '-r', '-z', commit, capture=True)
    digest = hashlib.sha256()
    with subprocess.Popen([*GIT, '-C', str(repo), 'cat-file', '--batch'], env=GIT_ENV,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as blobs:
        for row in listing.split(b'\0')[:-1]:
            meta, path = row.split(b'\t', 1)
            mode, kind, oid = meta.split()
            if kind != b'blob':
                raise ValueError(f'unsupported Git object in source: {path!r}')
            blobs.stdin.write(oid + b'\n')
            blobs.stdin.flush()
            header = blobs.stdout.readline().split()
            if len(header) != 3 or header[:2] != [oid, b'blob']:
                raise ValueError(f'missing Git blob for {path!r}')
            size = int(header[2])
            digest.update(mode + b' ' + header[2] + b' ' + path + b'\0')
            remaining = size
            while remaining:
                chunk = blobs.stdout.read(min(remaining, 1 << 20))
                if not chunk:
                    raise ValueError(f'truncated Git blob for {path!r}')
                digest.update(chunk)
                remaining -= len(chunk)
            if blobs.stdout.read(1) != b'\n':
                raise ValueError(f'invalid Git blob trailer for {path!r}')
        blobs.stdin.close()
        if blobs.wait():
            raise ValueError('git cat-file failed')
    return digest.hexdigest()


def source_pin(sources):
    pin = inputs.read_json(HERE / 'xnu.json')
    if pin['schema'] != 1 or pin['commit'] != sources['xnu']['commit']:
        raise ValueError('XNU content pin disagrees with unixnu.lock')
    if not inputs.SHA256.fullmatch(pin['sha256']):
        raise ValueError('invalid XNU source SHA-256 pin')
    return {**sources['xnu'], 'sha256': pin['sha256']}


def patch_plan(baseline, line, variant, top):
    manifest = inputs.baseline_pin()
    if baseline is None:
        upstream = [dict(row, path=f'baseline/{row["path"]}') for row in manifest['upstream']]
    else:
        upstream = inputs.baseline_patches(baseline, overlay=False)
    if [int(Path(row['path']).name[:4]) for row in upstream] != list(range(1, 50)):
        raise ValueError('expected the ordered upstream patches 0001–0049')
    return upstream + inputs.owned_baseline_patches() + [
        {'path': path.relative_to(REPO / 'patches').as_posix(), 'sha256': inputs.sha256(path)}
        for path in inputs.local_series(line, variant, top, standalone=True)
    ]


def held_patches():
    """Plan paths of the held k27 patches (patches/k27/HELD); PIANO_K27_HELD_PATCHES=1 keeps them in the kernel."""
    if os.environ.get('PIANO_K27_HELD_PATCHES') == '1':
        return []
    tracked = {path.name for path in (REPO / 'patches/k27').glob('*.patch')}
    unknown = [name for name in inputs.held_patches() if name not in tracked]
    if unknown:
        raise ValueError(f'patches/k27/HELD names patches that are not tracked: {", ".join(unknown)}')
    return [f'k27/{name}' for name in inputs.held_patches()]


def added_lines(data):
    """{path: [added lines]} of a patch that adds and never removes; any removed line is an error."""
    added, path, hunk = {}, None, False
    for line in data.split(b'\n'):
        if line.startswith(b'diff --git '):
            path, hunk = line.split(b' b/', 1)[1].decode(), False
        elif line.startswith(b'+++ b/'):
            path, hunk = line[6:].decode(), False
        if path is not None and path not in added:
            added[path] = []
        if line.startswith(b'@@'):
            hunk = True
        elif hunk and line[:1] == b'+':
            added[path].append(line[1:])
        elif hunk and line[:1] == b'-':
            raise ValueError(f'{path}: a held patch removes a line, it cannot be withheld')
    return added


def withhold(checkout, before, after, data):
    """Take a held patch out of the checkout again after the rest of the series applied on top of it.

    Later patches' hunks carry the held patch's lines as their context, so the series applies with it in place.
    Each file is merged three ways (base: with the patch, ours: now, theirs: without it). A conflict keeps our
    lines minus the patch's added ones, so a later patch's lines next to or inside the held block stay where
    they are. The result must be exactly our file without the patch's added lines.
    """
    added = added_lines(data)
    with TemporaryDirectory(dir=checkout) as temp:
        temp = Path(temp)
        for index, (path, lines) in enumerate(added.items()):
            ours = checkout / path
            if not lines or not ours.is_file():
                continue  # nothing added, or a later patch removed the file altogether
            names = [temp / f'{index}-{name}' for name in ('ours', 'base', 'theirs', 'merged')]
            shutil.copyfile(ours, names[0])
            names[1].write_bytes(git(checkout, 'show', f'{after}:{path}', capture=True))
            if git(checkout, 'ls-tree', '--name-only', before, path, capture=True):
                names[2].write_bytes(git(checkout, 'show', f'{before}:{path}', capture=True))
            else:
                names[2].write_bytes(b'')
            result = subprocess.run(['git', 'merge-file', '-p', '-L', 'daily', '-L', 'held', '-L', 'without', *map(str, names[:3])],
                                    stdout=subprocess.PIPE)
            if result.returncode < 0 or (result.stdout and not result.stdout.endswith(b'\n')):
                raise ValueError(f'{path}: merge-file failed')
            remaining, output, state, block = Counter(lines), [], None, []
            for line in result.stdout.split(b'\n')[:-1]:
                if line.startswith(b'<<<<<<< '):
                    state = 'ours'
                elif state == 'ours' and line == b'=======':
                    state = 'theirs'
                elif state == 'theirs' and line.startswith(b'>>>>>>> '):
                    # Ours: the later patches' lines; the held patch's added ones go.
                    for kept in block:
                        if remaining[kept]:
                            remaining[kept] -= 1
                        else:
                            output.append(kept)
                    state, block = None, []
                elif state == 'ours':
                    block.append(line)
                elif state is None:
                    output.append(line)
            if state is not None:
                raise ValueError(f'{path}: unresolved conflict markers')
            if Counter(ours.read_bytes().split(b'\n')[:-1]) - Counter(output) != Counter(lines):
                raise ValueError(f'{path}: a later patch changed a line of the held patch; it cannot be withheld')
            if output:
                ours.write_bytes(b''.join(line + b'\n' for line in output))
            else:
                ours.unlink()
    git(checkout, 'add', '-A')
    # Like apply_patch(), make the commit identity reproducible so independently staged retries record the same head.
    date = '2000-01-01T00:00:00+00:00'
    subprocess.run([*GIT, '-C', str(checkout), 'commit', '-qm', f'Withhold {len(added)} files of a held patch'],
                   env=dict(GIT_ENV, GIT_AUTHOR_DATE=date, GIT_COMMITTER_DATE=date), check=True)


def verified_patch(entry, baseline, url):
    group, name = entry['path'].split('/')
    if group == 'baseline' and baseline is None:
        with urlopen(f'{url}/{name}', timeout=30) as file:
            data = file.read()
    else:
        path = baseline / name if group == 'baseline' else REPO / 'patches' / entry['path']
        data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != entry['sha256']:
        raise ValueError(f'{entry["path"]}: patch SHA-256 differs from the plan')
    return data


def apply_patch(checkout, entry, data):
    headers = data.split(b'\n\n', 1)[0]
    if data.startswith(b'From ') and re.search(rb'^From: .*<[^ <>]+@[^ <>]+>', headers, re.M):
        command = ['am', '-q', '--committer-date-is-author-date', '--whitespace=nowarn']
    else:
        # Some tracked deltas have no complete mail envelope. Their original
        # attribution stays in the patch and its series README.
        command = ['apply', '--index', '--whitespace=nowarn', '-']
    result = subprocess.run([*GIT, '-C', str(checkout), *command], input=data, env=GIT_ENV)
    if result.returncode:
        raise ValueError(f'{entry["path"]}: patch does not apply to pinned XNU')
    if command[0] == 'apply':
        date = '2000-01-01T00:00:00+00:00'
        subprocess.run([*GIT, '-C', str(checkout), 'commit', '-qm', f'Apply {entry["path"]}'],
                       env=dict(GIT_ENV, GIT_AUTHOR_DATE=date, GIT_COMMITTER_DATE=date), check=True)


def check_checkout(destination, metadata, state_file):
    state = inputs.read_json(state_file)
    if state['plan'] != metadata or revision(destination, 'HEAD') != state['head']:
        raise ValueError(f'{destination}: source or patch plan changed, use a fresh build root')
    if git(destination, 'status', '--porcelain', '--untracked-files=all', '--ignored', capture=True):
        raise ValueError(f'{destination}: staged XNU checkout is dirty')
    pin = metadata['xnu']
    if tree_sha256(destination, pin['commit']) != pin['sha256']:
        raise ValueError(f'{destination}: XNU source tree SHA-256 differs from its pin')
    return state


def _apply_series(checkout, metadata, baseline, url):
    applied = {}
    for entry in metadata['patches']:
        if not entry['path'].startswith(('armdtplatform/', 'armcpu/')):
            before = revision(checkout, 'HEAD')
            apply_patch(checkout, entry, verified_patch(entry, baseline, url))
            applied[entry['path']] = (before, revision(checkout, 'HEAD'))
    # The held patches stay in the series so the later hunks' context holds, and come out last.
    for path in reversed(metadata.get('held', ())):
        before, after = applied[path]
        entry = next(entry for entry in metadata['patches'] if entry['path'] == path)
        withhold(checkout, before, after, verified_patch(entry, baseline, url))
    return {'plan': metadata, 'head': revision(checkout, 'HEAD'),
            'tree': revision(checkout, 'HEAD^{tree}')}


def stage(destination, metadata, source, baseline):
    if destination.is_symlink():
        raise ValueError(f'{destination}: expected an owned checkout directory')
    destination = destination.parent.resolve() / destination.name
    for supplied in (source, baseline):
        if supplied and destination.is_relative_to(Path(supplied).resolve()):
            raise ValueError('the XNU checkout must be outside the input directories')
    state_file = Path('.git/piano-source.json')
    pin = metadata['xnu']
    upstream = metadata['baseline_commit']
    url = f'https://raw.githubusercontent.com/Droid-VM/macOS-DroidVM/{upstream}/patches/xnu-12377'
    if destination.exists():
        if not (destination / state_file).is_file():
            raise ValueError(f'{destination}: existing checkout has no source record')
        state = inputs.read_json(destination / state_file)
        if state['plan'] == metadata and revision(destination, 'HEAD') == state['head']:
            return check_checkout(destination, metadata, destination / state_file)
        # A changed patch plan restages in place from the pinned commit: git rewrites only the files a patch names, so
        # every unchanged source keeps its mtime and the XNU build recompiles only the modified translation units.
        try:
            revision(destination, pin['commit'])
        except subprocess.CalledProcessError:
            shutil.rmtree(destination)
        else:
            if tree_sha256(destination, pin['commit']) != pin['sha256']:
                raise ValueError('XNU source commit or tree SHA-256 differs from its pin')
            git(destination, 'checkout', '-q', '--detach', pin['commit'])
            state = _apply_series(destination, metadata, baseline, url)
            (destination / state_file).write_text(json.dumps(state, indent=2) + '\n')
            return state

    destination.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix='.xnu-', dir=destination.parent) as temp:
        root = Path(temp)
        checkout = root / 'checkout'
        checkout.mkdir()
        git(checkout, 'init', '-q')
        git(checkout, 'fetch', '-q', '--no-tags', '--depth=1', source or pin['git'], pin['commit'])
        if revision(checkout, 'FETCH_HEAD') != pin['commit'] or tree_sha256(checkout, pin['commit']) != pin['sha256']:
            raise ValueError('XNU source commit or tree SHA-256 differs from its pin')
        git(checkout, 'checkout', '-q', '--detach', pin['commit'])
        state = _apply_series(checkout, metadata, baseline, url)
        (checkout / state_file).write_text(json.dumps(state, indent=2) + '\n')
        # Publish only after the complete series applied. A failed fetch or am
        # leaves no checkout for a retry to mistake for a finished source.
        checkout.rename(destination)
        return state


def withhold_legacy(checkout):
    """The legacy 27.3 relink: take the held patches out of a clone whose loop committed them as "k27 NAME"."""
    for name in reversed(inputs.held_patches()):
        subject = f'k27 {name[:-len(".patch")]}'
        commits = git(checkout, 'log', '--format=%H', '--fixed-strings', f'--grep={subject}', 'HEAD').split()
        if len(commits) != 1:
            raise ValueError(f'{checkout}: expected the one "{subject}" commit to withhold, found {len(commits)}')
        withhold(checkout, commits[0] + '^', commits[0], (REPO / 'patches/k27' / name).read_bytes())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--line', choices=inputs.LINES)
    parser.add_argument('--variant', choices=inputs.VARIANTS)
    parser.add_argument('--top', type=int)
    parser.add_argument('--baseline', type=Path, help='pinned upstream 0001–0049 directory')
    parser.add_argument('--xnu-repo', type=Path, help='local Git mirror of the pinned Apple source')
    parser.add_argument('--stage', type=Path, help='publish an isolated checkout at this path')
    parser.add_argument('--withhold-held', type=Path, metavar='CLONE',
                        help='legacy clone: take the held k27 patches out of its out/k27/xnu')
    args = parser.parse_args()
    try:
        if args.withhold_held:
            withhold_legacy(args.withhold_held.resolve(strict=True) / 'out/k27/xnu')
            return
        if not (args.line and args.variant and args.top):
            parser.error('--line, --variant and --top are required')
        sources = inputs.source_pins()
        metadata = {'xnu': source_pin(sources), 'baseline_commit': inputs.baseline_pin()['upstream_commit'],
                    'line': args.line, 'variant': args.variant, 'base_series_top': args.top,
                    'patches': patch_plan(args.baseline, args.line, args.variant, args.top),
                    'held': held_patches()}
        if args.stage:
            source = str(args.xnu_repo.resolve(strict=True)) if args.xnu_repo else None
            metadata = stage(args.stage.absolute(), metadata, source, args.baseline)
        print(json.dumps(metadata, indent=2))
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(2, f'k27 source: {error}\n')


if __name__ == '__main__':
    main()
