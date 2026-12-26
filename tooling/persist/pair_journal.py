#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Select one private, immutable Piano ESP copy and ABI-named Direct bundle.

The durable journal is .<pair>.pending/manifest.json plus the actual received
prefixes. No offset can run ahead of the bytes. After read-back and a directory
rename, current is the sole commit point. Readers use the returned generation
for BOTH products. Never prune a generation under a reader or on rollback.
"""
import argparse
from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import plistlib
import re
import stat
import struct
import sys
import tempfile

import payload_update as pu
from payload_update import common, need, Refused

ABI = common.by_path('gpu_abi', Path(__file__).resolve().parents[1] / 'k27/check-gpu-abi-match.py')
KC = 'EFI/UniXNU/Payloads/kernel.macho'
IMAGE = 'esp.img'
MANIFEST = 'manifest.json'
BLOCK = 4 << 20


def encode(obj):
    return (json.dumps(obj, sort_keys=True, separators=(',', ':'), allow_nan=False) + '\n').encode()


def identity(manifest):
    return pu.file_sha256(encode(manifest))


def regular(path):
    info = path.lstat()
    need(stat.S_ISREG(info.st_mode), f'{path.name}: expected a regular file')
    return info


def directory(path):
    need(stat.S_ISDIR(path.lstat().st_mode), f'{path.name}: expected a directory')


def products(esp, bundle):
    regular(esp)
    need(re.fullmatch(r'NativeAdrenoMetal[0-9]*\.bundle', bundle.name), 'invalid plugin bundle name')
    directory(bundle)
    result = {IMAGE: esp}

    def visit(folder):
        for path in sorted(folder.iterdir()):
            if stat.S_ISDIR(path.lstat().st_mode):
                visit(path)
            else:
                regular(path)
                result[path.relative_to(bundle.parent).as_posix()] = path
    visit(bundle)
    return result


def facts(path):
    info = regular(path)
    return {'sha256': common.sha(path), 'bytes': info.st_size, 'executable': bool(info.st_mode & 0o111)}


def inspect(esp, bundle):
    """Check actual installed selection and ABI, including the W-232 dependency."""
    fat = common.fat32_read(esp)
    need(not fat['problems'], 'invalid FAT32: ' + ', '.join(fat['problems']))
    files = fat.pop('files')
    layout = pu.target_layout(files, None)
    menu = common.toml_loads(files['EFI/UniXNU/unixnu.toml'].decode())
    active = [row for row in menu['entry'] if row['id'] == menu['boot']['default']]
    need(len(active) == 1 and active[0].get('type') == 'xnu'
         and active[0].get('path') == 'Payloads/kernel.macho', 'wrong default KC')
    for name in (KC, pu.ADT_PATH, KC + '.trustcache', pu.SEED_PATH):
        need(files.get(name), f'missing {name}')
    try:
        common.seed_info(files[pu.SEED_PATH])
    except (SystemExit, struct.error) as error:
        raise Refused(f'invalid seed: {error}') from error
    window = common.adt_ram_window(files[pu.ADT_PATH]) or pu.DEFAULT_WINDOW_MIB * pu.MIB
    contents = bundle / 'Contents'
    exe = contents / 'MacOS/NativeAdrenoMetal'
    direct = contents / 'MacOS/libpiano_a830_direct.dylib'
    need(plistlib.loads((contents / 'Info.plist').read_bytes()).get('CFBundleExecutable') == exe.name,
         'wrong plugin executable')
    # The same app-library resources required by verify-abi-plugin-pre-esp.
    # Preserve and hash the seal as supplied. Trust qualification stays with Int.
    for part in ('Resources/gpu_bvh.metallib', '_CodeSignature/CodeResources'):
        need(regular(contents / part).st_size, f'empty {part}')
    mode = regular(exe)
    need(mode.st_size and mode.st_mode & 0o111, 'missing executable')
    kc = files[KC]
    try:
        common.check_kc(kc, name=KC)
        with tempfile.TemporaryDirectory(prefix='pair-kc-') as tmp:
            image = Path(tmp) / 'collection'
            image.write_bytes(kc)
            version, plugin, _, _ = ABI.PLUGIN_NAME.kc_definition(image)
            ABI.check_bundle_name(version, bundle)
            ABI.check_direct(image, direct, exe)
            need(ABI.markers(exe.read_bytes()) == [version], 'plugin ABI marker missing')
    except (ABI.Refused, ABI.Unreadable, ValueError) as error:
        raise Refused(str(error)) from error
    if any(b'piano-a830-needs-scanout=1' in p.read_bytes() for p in (exe, direct)):
        need(b'native-adreno-scanout\0' in kc, 'Direct requires scanout support')
    neighbors = {name: pu.file_sha256(data) for name, data in files.items()
                 if name not in (KC, pu.ADT_PATH, KC + '.trustcache')}
    return {'layout': layout, 'geometry': identity(fat), 'window': window,
            'neighbors': identity(neighbors), 'kc': pu.file_sha256(kc), 'abi': version, 'plugin': plugin}


def describe(esp, bundle, *, parent, panel, build):
    if parent is not None:
        pu.normalize_sha(parent, 'rollback pair')
    need(panel in pu.PANELS, 'missing panel')
    pu.normalize_sha(build['key'], 'build key')
    paths = products(esp, bundle)
    return {'kind': 'piano-k273-pair', 'parent': parent, 'panel': panel, 'build': build,
            'image': inspect(esp, bundle), 'files': {name: facts(path) for name, path in paths.items()}}


def matches(record, measured):
    return all(record.get(k) == v for k, v in measured.items())


def read_manifest(folder, expected):
    pu.normalize_sha(expected, 'pair')
    directory(folder)
    regular(folder / MANIFEST)
    doc = json.loads((folder / MANIFEST).read_bytes())
    need(identity(doc) == expected, 'manifest hash mismatch')
    return doc


def verify(folder, expected):
    doc = read_manifest(folder, expected)
    # No path in a supplied document is used to traverse the store.
    bundles = list(folder.glob('NativeAdrenoMetal*.bundle'))
    need(len(bundles) == 1, 'missing or ambiguous bundle')
    actual = describe(folder / IMAGE, bundles[0], parent=doc['parent'], panel=doc['panel'], build=doc['build'])
    need(doc['files'].keys() == actual['files'].keys(), 'product inventory changed')
    for name, attrs in actual.pop('files').items():
        need(matches(doc['files'][name], attrs), f'{name}: product hash or length mismatch')
    need(matches(doc['image'], actual.pop('image')) and matches(doc, actual), 'pair read-back mismatch')
    return doc


def compatible(old, new):
    need(old['panel'] == new['panel'], 'wrong panel')
    for key in ('layout', 'geometry', 'neighbors'):
        need(old['image'][key] == new['image'][key], f'incompatible {key}')
    need(new['image']['window'] <= old['image']['window'], 'unproven RAM window')


@contextmanager
def locked(root):
    info = root.lstat()
    need(stat.S_ISDIR(info.st_mode) and info.st_uid == os.getuid() and not info.st_mode & 0o077,
         'use a private staging directory')
    fd = os.open(root, os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield
    finally:
        os.close(fd)


def sync_dir(path):
    fd = os.open(path, os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def replace(path, data):
    tmp = path.with_name('.' + path.name + '.tmp')
    # A leftover temporary name may itself be a link. Never open it for writing.
    tmp.unlink(missing_ok=True)
    with tmp.open('xb') as stream:
        need(stream.write(data) == len(data), 'short journal write')
        stream.flush()
        os.fsync(stream.fileno())
    os.replace(tmp, path)
    sync_dir(path.parent)


def transfer(source, dest, expected):
    """Request just the tail, then verify the whole file. If a resumed prefix
    was stale, retry once from zero. Lengthless streams replay up to EOF."""
    start = 0
    if dest.exists():
        info = regular(dest)
        need(info.st_nlink == 1, 'linked staging file')
        if source.seekable() and info.st_size <= expected['bytes']:
            start = info.st_size
    for offset in ((start, 0) if start else (0,)):
        if start:
            source.seek(offset)
        with dest.open('r+b' if dest.exists() else 'x+b') as out:
            out.seek(offset)
            while chunk := source.read(BLOCK):
                need(out.tell() + len(chunk) <= expected['bytes'], 'oversized transfer')
                need(out.write(chunk) == len(chunk), 'short transfer')
            out.truncate()
            os.fchmod(out.fileno(), 0o700 if expected['executable'] else 0o600)
            out.flush()
            os.fsync(out.fileno())
        if matches(expected, facts(dest)):
            return
    raise Refused(f'{dest.name}: product hash or length mismatch')


def assemble(stage, doc, sources):
    need(sources.keys() == doc['files'].keys(), 'product inventory changed')
    folders = {stage}
    for name, path in sources.items():
        dest = stage / name
        parent = stage
        for part in Path(name).parts[:-1]:
            parent = parent / part
            parent.mkdir(exist_ok=True)
            directory(parent)
            folders.add(parent)
        with path.open('rb') as stream:
            transfer(stream, dest, doc['files'][name])
    for folder in sorted(folders, key=lambda p: (-len(p.parts), str(p))):
        sync_dir(folder)


def current(root):
    path = root / 'current'
    try:
        regular(path)
    except FileNotFoundError:
        return None
    return pu.normalize_sha(path.read_text().strip(), 'current')


def selected(root):
    key = current(root)
    need(key is not None, 'no selected pair')
    verify(root / key, key)
    return key


def publish(root, doc, esp, bundle):
    key = identity(doc)
    parent = doc['parent']
    if parent is not None:
        pu.normalize_sha(parent, 'parent')
    with locked(root):
        active = current(root)
        need(active in (parent, key), 'wrong rollback parent')
        final = root / key
        if parent is not None:
            compatible(verify(root / parent, parent), doc)
        if not final.exists():
            need(active != key, 'selected pair is missing')
            sources = products(esp, bundle)
            stage = root / ('.' + key + '.pending')
            stage.mkdir(exist_ok=True)
            directory(stage)
            sync_dir(root)
            journal = stage / MANIFEST
            if journal.exists():
                regular(journal)
                need(journal.read_bytes() == encode(doc), 'journal mismatch')
            else:
                replace(journal, encode(doc))
            disk = os.statvfs(stage)
            block = disk.f_frsize
            # Reserve a block per new directory and the pointer temporary file.
            needed = 2 + len({parent for name in sources for parent in Path(name).parents})
            for name, source in sources.items():
                size = regular(source).st_size
                need(size == doc['files'][name]['bytes'], 'source size mismatch')
                dest = stage / name
                have = regular(dest).st_size if dest.exists() else 0
                needed += max(0, (size + block - 1) // block - have // block)
            need(needed <= disk.f_bavail, 'insufficient staging space')
            assemble(stage, doc, sources)
            verify(stage, key)
            os.rename(stage, final)
        # Also flush after a previous invocation died just after rename.
        sync_dir(root)
        candidate = verify(final, key)
        if parent is not None:
            compatible(verify(root / parent, parent), candidate)
        need(current(root) == active, 'selection changed')
        if active != key:
            replace(root / 'current', (key + '\n').encode())
    return key


def rollback(root, expected, parent):
    pu.normalize_sha(expected, 'current pair')
    pu.normalize_sha(parent, 'rollback pair')
    with locked(root):
        active = current(root)
        need(active in (expected, parent), 'wrong current pair')
        # Even a damaged new product can be rolled back. Its manifest must
        # still match the pinned identity and name the exact verified parent.
        newer = read_manifest(root / expected, expected)
        need(newer['parent'] == parent, 'wrong rollback parent')
        compatible(verify(root / parent, parent), newer)
        replace(root / 'current', (parent + '\n').encode())
    return parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('store', type=Path)
    commands = parser.add_subparsers(dest='action', required=True)
    commands.add_parser('selected')
    put = commands.add_parser('publish')
    put.add_argument('manifest', type=Path)
    put.add_argument('expected')
    put.add_argument('esp', type=Path)
    put.add_argument('bundle', type=Path)
    back = commands.add_parser('rollback')
    back.add_argument('expected')
    back.add_argument('parent')
    args = parser.parse_args()
    if args.action == 'publish':
        regular(args.manifest)
        doc = json.loads(args.manifest.read_bytes())
        need(identity(doc) == args.expected, 'unexpected manifest')
        print(publish(args.store, doc, args.esp, args.bundle))
    elif args.action == 'rollback':
        print(rollback(args.store, args.expected, args.parent))
    else:
        print(selected(args.store))


if __name__ == '__main__':
    try:
        main()
    except (Refused, OSError, ValueError, KeyError, TypeError) as error:
        sys.exit(f'pair refused: {error}')
