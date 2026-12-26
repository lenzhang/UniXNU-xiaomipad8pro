#!/usr/bin/env python3
"""Extend a verified c179 translator with the installed Metal lineage."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys

SCOPE = Path(__file__).resolve().parent
SOURCE = SCOPE / 'source'
FRONTEND = SOURCE / 'build/c179-frontend-inputs'
BRIDGE = SCOPE.parent / 'build-metal-bridge.py'
HASH_TREE = SCOPE.parents[1] / 'kernel/build-kernel.py'


def run(*args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def hash_tree(path):
    return subprocess.check_output([sys.executable, '-B', HASH_TREE, '--hash-tree', path],
                                   text=True).strip()


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def apply(tree, patch, *options):
    # The archived snapshot contains a few insertions with zero lines of context.
    run('git', '-C', tree, 'apply', '--unidiff-zero', '--whitespace=nowarn', *options, patch)


def main(c179, work, installed_patches):
    start = c179 / 'bridge-inputs/c179.json'
    run(sys.executable, '-B', BRIDGE, start, '--check-inputs')
    manifest = SOURCE / 'bridge-inputs/bridge-manifest.json'
    data = json.loads(manifest.read_text())
    base = json.loads(start.read_text())
    prefix = base['patches']
    if data['patches'][:len(prefix)] != prefix or data['translator_commit'] != base['translator_commit']:
        raise ValueError('the installed series must extend the prepared c179 lineage')
    for entry in data['patches']:
        path = manifest.parent / entry['path']
        if sha(path) != entry['sha256']:
            raise ValueError(f'patch hash mismatch: {path.name}')
        entry['path'] = str(path)

    translator, adapter = work / 'translator', work / 'adapter'
    native_metal = (manifest.parent / data['native_metal']['path']).resolve()
    if hash_tree(native_metal) != data['native_metal']['sha256']:
        raise ValueError('installed adapter hash mismatch')
    shutil.copytree(c179 / 'work/translator', translator, ignore=shutil.ignore_patterns('.git'))
    shutil.copytree(native_metal, adapter)
    for tree in (translator, adapter):
        run('git', '-C', tree, 'init', '-q')
    for entry in data['patches'][len(prefix):]:
        # The adapter snapshot already contains the manifest's adapter-side changes.
        apply(translator, entry['path'], '--include=crates/**')

    shareable = manifest.parent / 'patches/runtime-shareable-defined-c179.patch'
    apply(translator, shareable)
    data['patches'].append({'path': str(shareable), 'sha256': sha(shareable)})
    present = {entry['path'] for entry in data['patches']}
    rebases = {
        'render-icb-a830-bound-replay-installed.patch': 'render-icb-a830-bound-replay-c179.patch',
        'stitching-link-diagnostics-installed.patch': 'stitching-link-diagnostics-c179.patch',
    }
    for patch in installed_patches:
        patch = Path(patch)
        if str(patch) in present:
            continue
        if patch.name in rebases:
            patch = patch.with_name(rebases[patch.name])
        target = translator if any(line.startswith(b'--- a/crates/') for line in patch.read_bytes().splitlines()) else adapter
        apply(target, patch)
        data['patches'].append({'path': str(patch), 'sha256': sha(patch)})

    for name, tree in (('translator', translator), ('native_metal', adapter)):
        shutil.rmtree(tree / '.git')
        data[name] = {'path': str(tree), 'sha256': hash_tree(tree)}
    for name in ('target_spec', 'cargo_lock'):
        data[name]['path'] = str(manifest.parent / data[name]['path'])
    (work / 'bridge-manifest.json').write_text(json.dumps(data, indent=2) + '\n')

    hybrid = work / 'hybrid/work'
    hybrid.mkdir(parents=True)
    (hybrid / 'frontend').symlink_to(FRONTEND / 'AdrenoMetal')
    (hybrid / 'piano').symlink_to(FRONTEND / 'piano')
    (hybrid.parent / 'release').write_text('installed-direct\n')
    pure = work / 'pure-direct'
    pure.mkdir()
    # Pure only uses the c179 plugin and the same Direct device and AIR compiler.
    (pure / 'work').symlink_to(c179 / 'work')
    (pure / 'release').write_text((c179 / 'release').read_text())
    print(f'Unified c179 bridge inputs: {len(data["patches"])} lineage patches')


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), sys.argv[3:])
