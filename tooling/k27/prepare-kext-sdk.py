#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Extract the native kext compile inputs once from a configured k27 tree.

Only the paths in k27-kext-inputs.txt are copied. See kext-sdk.md for
refreshing this inventory, using the bundle and supplying KC link inputs.
"""

import argparse
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile

from k27_tree import (CONFIG, MANIFEST, RECIPES, REPO, SDK_NAME, checked_sdk,
                      checksums, digest, find_sdk, k27_tree, verify)

INVENTORY = Path(__file__).with_name('k27-kext-inputs.txt')


def roots(tree, obj):
    headers = tree / 'out/x12377'
    return {'obj': headers / 'build/xnu' / obj, 'xnu': tree / 'out/k27/xnu',
            'headers': headers, 'kdk': tree / 'out/k27/kdk-notb'}


def relative(path, sources):
    for prefix, root in sources.items():
        if path.is_relative_to(root):
            return (Path(prefix) / path.relative_to(root)).as_posix()
    raise ValueError(f'unknown kext input root for {path}')


def inventory(tree, sources, deps):
    paths = set()
    for dep in deps.glob('*/*.d'):
        # Clang reports generated headers relative to the language-specific cwd.
        recipe = RECIPES[dep.with_suffix('').suffix]
        cwd = sources['obj'] / CONFIG / Path(recipe).parent
        rule = dep.read_text().replace('\\\n', ' ').partition(':')[2]
        if not rule:
            raise ValueError(f'missing dependency rule in {dep}')
        for name in shlex.split(rule):
            # Keep logical include paths even where the tree uses SDK symlinks.
            path = Path(os.path.normpath(cwd / name))
            if path.is_relative_to(tree):
                paths.add(relative(path, sources))
            elif path.is_relative_to(REPO / 'out/k27/inc-gfx'):
                paths.add('headers/' + path.relative_to(REPO / 'out/k27').as_posix())
    if not paths:
        raise ValueError(f'no tree dependencies under {deps}')
    return sorted(paths)


def write_json(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')


def relocate(path, sources, sdk):
    # -MJ records end with a comma. The original source, compiler and output
    # are replaced at compile time and must not leak host paths into the SDK.
    record = json.JSONDecoder().raw_decode(path.read_text())[0]
    cwd = relative(path.parent, sources)
    args = iter(record['arguments'][1:])
    result = ['clang']
    for arg in args:
        if arg == record['file']:
            arg = '@SOURCE@'
        elif arg == '-o':
            next(args)
            result.extend(['-o', '@OBJECT@'])
            continue
        elif arg == '-I':
            include = next(args)
            if include == '.':
                result.extend(['-I', '.'])
            else:
                name = relative(Path(include), sources)
                if (sdk / name).is_dir():
                    result.extend(['-I', '@SDK@/' + name])
            continue
        elif arg.startswith('-fsanitize-ignorelist='):
            name = relative(Path(arg.split('=', 1)[1]), sources)
            if not (sdk / name).is_file():
                raise ValueError(f'missing sanitizer input {name}')
            arg = '-fsanitize-ignorelist=@SDK@/' + name
        elif arg.startswith('/') or '=/' in arg:
            raise ValueError(f'unrelocated argument in {path.name}: {arg}')
        result.append(arg)
    return {'arguments': result, 'directory': '@SDK@/' + cwd, 'file': '@SOURCE@'}


def populate(sdk, sources):
    for entry in INVENTORY.read_text().splitlines():
        prefix, name = entry.split('/', 1)
        target = sdk / entry
        if '..' in target.parts or Path(name).is_absolute() or not (
                name.endswith('.h') or name == 'san/kasan-denylist-arm64'):
            raise ValueError(f'unexpected inventory entry {entry}')
        target.parent.mkdir(parents=True, exist_ok=True)
        source = sources[prefix] / name
        if name == 'san/kasan-denylist-arm64':
            # The generated list can refer to a different build host from
            # the recipes. Keep the XNU source globs relative to its root.
            target.write_text(re.sub(r'^src:/[^\n]*/xnu/', 'src:*/xnu/', source.read_text(), flags=re.M))
        else:
            shutil.copyfile(source, target)
    for recipe in RECIPES.values():
        record = relocate(sources['obj'] / CONFIG / recipe, sources, sdk)
        write_json(sdk / 'recipes' / recipe, record)
    files = {p.relative_to(sdk).as_posix(): digest(p) for p in sdk.rglob('*') if p.is_file()}
    manifest = {'schema': 1, 'name': SDK_NAME, 'config': CONFIG, 'files': files,
                'xnu_baseline': json.loads((REPO / 'tooling/kernel/xnu.json').read_bytes())['tag'],
                'inventory_sha256': digest(INVENTORY)}
    write_json(sdk / MANIFEST, manifest)
    (sdk / 'SHA256SUMS').write_text(checksums({**files, MANIFEST: digest(sdk / MANIFEST)}))
    verify(sdk)


def private_destination(path):
    # Also protect --out and --archive in a different Git checkout.
    parent = next(p for p in path.parents if p.exists())
    git = subprocess.run(['git', '-C', parent, 'rev-parse', '--show-toplevel'],
                         text=True, capture_output=True)
    if git.returncode and any((p / '.git').exists() for p in (parent, *parent.parents)):
        raise ValueError(f'could not decide whether {path} is git-ignored: {git.stderr.strip()}')
    if git.returncode == 0 and subprocess.run(
            ['git', '-C', parent, 'check-ignore', '-q', '--', path]).returncode:
        raise ValueError(f'{path} must be git-ignored (use out/) or outside a checkout')


def archive(sdk, path):
    if path.is_relative_to(sdk.resolve()):
        raise ValueError('write the archive outside the SDK directory')
    private_destination(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        tar = Path(tmp) / 'sdk.tar'
        with tarfile.open(tar, 'w', format=tarfile.PAX_FORMAT) as stream:
            for src in sorted(sdk.rglob('*')):
                if src.is_file():
                    info = tarfile.TarInfo((SDK_NAME / src.relative_to(sdk)).as_posix())
                    info.size = src.stat().st_size
                    with src.open('rb') as f:
                        stream.addfile(info, f)
        compressed = tar.with_suffix('.tar.zst')
        subprocess.run(['zstd', '-q', '-T1', '-19', tar, '-o', compressed], check=True)
        compressed.replace(path)
    print(f'{digest(path)}  {path}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, help='configured source (default PIANO_K27_TREE)')
    parser.add_argument('--obj', default=os.environ.get('K27_OBJ', 'k27-native-obj'))
    parser.add_argument('--out', type=Path, help='SDK directory (default PIANO_K27_SDK or out/k27-kext-sdk)')
    parser.add_argument('--archive', type=Path, help='also write a deterministic .tar.zst (needs zstd)')
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--verify', action='store_true', help='verify an existing bundle without a source tree')
    group.add_argument('--list-deps', type=Path, help='print a fresh inventory from K27_KEXT_DEPS')
    args = parser.parse_args()
    if args.verify:
        sdk = (args.out or find_sdk() or REPO / 'out' / SDK_NAME).expanduser().resolve()
    else:
        tree = (args.tree or k27_tree()).expanduser().resolve()
        sources = roots(tree, args.obj)
        if args.list_deps:
            print('\n'.join(inventory(tree, sources, args.list_deps)))
            return
        sdk = (args.out or Path(os.environ.get('PIANO_K27_SDK') or REPO / 'out' / SDK_NAME)).expanduser().resolve()
        private_destination(sdk)
        sdk.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=sdk.parent, prefix='.kext-sdk-') as tmp:
            stage = Path(tmp) / SDK_NAME
            populate(stage, sources)
            if sdk.exists() and any(sdk.iterdir()):
                verify(sdk)
                if digest(sdk / MANIFEST) != digest(stage / MANIFEST):
                    raise ValueError(f'{sdk} differs from this build. Choose another --out directory.')
            else:
                stage.rename(sdk)
    data = checked_sdk(sdk)
    print(f"{sdk}: verified {len(data['files'])} files, manifest SHA-256 {digest(sdk / MANIFEST)}")
    if args.archive:
        archive(sdk, args.archive.expanduser().resolve())


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        sys.exit(f'prepare-kext-sdk: {error}')
