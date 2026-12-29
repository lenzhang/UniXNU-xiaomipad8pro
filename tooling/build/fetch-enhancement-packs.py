#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify pinned enhancement packs and print the resulting directories, one per line."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import sys
import tarfile
import tempfile
import tomllib
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / 'tooling/update'), str(ROOT / 'tooling/build/support')]
import package
import guard


def pins():
    return {row['name']: row for row in tomllib.loads((ROOT / 'feeds.toml').read_text())['pack']}


def kernel_abi(name):
    if name == 'directmetal':
        plugin = runpy.run_path(str(ROOT / 'tooling/k27/plugin-name.py'))
        return plugin['definition'](ROOT / 'package/PianoA830/adreno830/NativeAdrenoABI.h')[0]
    header = (ROOT / 'package/PianoAne/PianoAneControl.h').read_text()
    match = re.search(r'^#define\s+kPianoAneControlVersion\s+(\d+)', header, re.M)
    if not match:
        raise ValueError('cannot determine PianoAne control ABI')
    return int(match[1])


def obtain(url, digest, target, local):
    # PIANO_PACKS_DIR is read-only. Cache only bytes checked against the feed.
    for folder in local:
        source = folder / target.name
        if source.is_file() and package.file_sha(source) == digest:
            shutil.copyfile(source, target)
            return
    with urllib.request.urlopen(url, timeout=90) as response, target.open('wb') as stream:
        shutil.copyfileobj(response, stream)


def verify_file(path, digest, gate, member=None):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f'{path.name}: SHA-256 mismatch')
    if issues := gate.member(member or path.name, data):
        raise ValueError(', '.join(issues))
    return data


def unpack(archive, manifest, dest, gate):
    # check_pack validated the manifest paths. Only write those exact paths, once, into an empty tree.
    remaining = {row['path']: row for row in manifest['files']}
    with tarfile.open(archive, 'r:gz') as tar:
        for member in tar:
            row = remaining.pop(member.name, None)
            if not row or not member.isfile():
                raise ValueError('unexpected, duplicate or non-regular archive member')
            if member.size != row['size']:
                raise ValueError(f'{member.name}: size mismatch')
            path = dest / member.name
            path.parent.mkdir(parents=True, exist_ok=True)
            with tar.extractfile(member) as src, path.open('xb') as stream:
                shutil.copyfileobj(src, stream)
            verify_file(path, row['sha256'], gate, member.name)
            path.chmod(0o755 if member.mode & 0o111 else 0o644)
    if remaining:
        raise ValueError(f'missing member {next(iter(remaining))}')


def same_tree(current, verified):
    """Leave a clean cache in place for readers staging the same pack concurrently."""
    if current.is_symlink() or not current.is_dir():
        return False
    if {p.name for p in current.iterdir()} != {p.name for p in verified.iterdir()}:
        return False
    for source in verified.iterdir():
        target = current / source.name
        if target.lstat().st_mode != source.stat().st_mode:
            return False
        if source.is_dir():
            if not same_tree(target, source):
                return False
        elif package.file_sha(target) != package.file_sha(source):
            return False
    return True


def fetch(pin, cache, dist=None):
    name = pin['name']
    key = package.PACK_ABI[name]
    abi = kernel_abi(name)
    if pin['abi_key'] != key or pin['abi_version'] != abi:
        raise ValueError(f'{name}: feed ABI mismatch for {key}, kernel requires {abi}')
    folder = cache / name
    folder.mkdir(parents=True, exist_ok=True)
    local = []
    if override := os.getenv('PIANO_PACKS_DIR'):
        local = [Path(override) / name, Path(override)]
    local.extend((folder, cache))
    gate = guard.Guard()
    with (folder / '.lock').open('a') as lock, tempfile.TemporaryDirectory(dir=folder) as tmp:
        fcntl.flock(lock, fcntl.LOCK_EX)
        work = Path(tmp)
        meta = work / f'{name}.manifest.json'
        obtain(pin['manifest_url'], pin['manifest_sha256'], meta, local)
        manifest = json.loads(verify_file(meta, pin['manifest_sha256'], gate))
        filename = package.check_pack(manifest, name, {key: abi})
        if filename != package.pack_filename(name, pin['version'], 'tar.gz') or manifest['pack_sha256'] != pin['pack_sha256']:
            raise ValueError(f'{name}: manifest version, format or pack SHA-256 differs from feed')
        archive = work / filename
        obtain(pin['archive_url'], pin['pack_sha256'], archive, local)
        if package.file_sha(archive) != pin['pack_sha256']:
            raise ValueError(f'{name}: archive SHA-256 mismatch')
        unpack(archive, manifest, work / 'verified', gate)
        if dist is not None:
            dist.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(dir=dist) as export:
                for product in (archive, meta):
                    copy = Path(export) / product.name
                    shutil.copyfile(product, copy)
                    copy.replace(dist / product.name)
        meta.replace(folder / meta.name)
        archive.replace(folder / filename)
        dest = folder / 'verified'
        if same_tree(dest, work / 'verified'):
            return dest
        if dest.exists() or dest.is_symlink():
            dest.rename(work / 'old')
        (work / 'verified').rename(dest)
        return dest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cache-dir', type=Path, default=ROOT / 'out/packs')
    parser.add_argument('--dist', type=Path, help='also copy the verified original archives and manifests here')
    parser.add_argument('--pack', choices=package.PACK_ABI, action='append', help='repeatable, default pinned packs')
    args = parser.parse_args()
    feeds = pins()
    selected = args.pack or list(feeds)
    for name in selected:
        if name == 'directinfer' and name not in feeds:
            raise ValueError('directinfer is retired from feeds.toml (OS NPU and FastRPC drivers build natively from UniXNU-piano)')
        print(fetch(feeds[name], args.cache_dir.resolve(), args.dist))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, package.Bad, tarfile.TarError, EOFError) as error:
        sys.exit(f'fetch-enhancement-packs: {error}')
