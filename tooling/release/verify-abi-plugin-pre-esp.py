#!/usr/bin/env python3
"""After the userland push, refuse an ESP write unless the new KC's plugin is intact.

Run on the tablet with the new staging directory, KC and trust cache. The KC's
ABI marker and MetalPluginName select the bundle. Every staged app2 row for
that bundle must exist at ROOT with the manifest's bytes/link target, owner and
mode; every Mach-O CDHash must be in the new trust cache. On any refusal, run
the installer's existing revert command (--revert COMMAND [ARG ...]) and return
nonzero. Only plugin rows are read; this program has no ESP operation.
"""
import argparse
import grp
import hashlib
import importlib.util
import os
import pwd
import re
import stat
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
HELPER = HERE / 'plugin-name.py'
if not HELPER.is_file():
    HELPER = HERE.parent.parent / 'tooling/k27/plugin-name.py'
_spec = importlib.util.spec_from_file_location('plugin_name', HELPER)
plugin_name = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(plugin_name)

MACHO = b'\xcf\xfa\xed\xfe'
FAT_MAGICS = {b'\xca\xfe\xba\xbe': '>', b'\xbe\xba\xfe\xca': '<'}
GPU_APP_BASE = '/private/var/ngpu/app-library/Frameworks'
GPU_ADDONS = '/private/var/ngpu/addons'
GPU_OS_LINKS = '/private/var/ngpu/app-library/FrameworksInOS'    # tooling/userland/stage.py
GPU_APP_POINT = '/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks'
SUM = re.compile(r'([0-9a-f]{64})  (.+)')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def safe_relative(name):
    return name and not name.startswith('/') and not any(part in ('', '.', '..') for part in name.split('/'))


def manifest_rows(staging):
    staging = Path(staging)
    sums = {}
    for line in (staging / 'SHA256SUMS').read_text().splitlines():
        match = SUM.fullmatch(line)
        if not match or not safe_relative(match[2]):
            raise ValueError(f'{staging}/SHA256SUMS: malformed row {line!r}')
        sums[match[2]] = match[1]
    for line in (staging / 'manifest.tsv').read_text().splitlines():
        if line and not line.startswith('#'):
            fields = line.split('\t')
            if len(fields) == 10:
                yield fields, sums


def thin_cdhash(data):
    """SHA-256 (truncated to 20 bytes) of a thin arm64 Mach-O's SHA-256 CodeDirectory."""
    if data[:4] != MACHO:
        return None
    try:
        count, = struct.unpack_from('<I', data, 16)
        at = 32
        for _ in range(count):
            command, size = struct.unpack_from('<II', data, at)
            if size < 8:
                raise ValueError('short Mach-O load command')
            if command == 0x1d:
                offset, length = struct.unpack_from('<II', data, at + 8)
                blob = data[offset:offset + length]
                magic, _, blobs = struct.unpack_from('>III', blob, 0)
                if magic != 0xfade0cc0:
                    raise ValueError('no embedded signature')
                for index in range(blobs):
                    _, start = struct.unpack_from('>II', blob, 12 + 8 * index)
                    cd_magic, cd_length = struct.unpack_from('>II', blob, start)
                    if cd_magic == 0xfade0c02 and blob[start + 37] == 2:
                        return hashlib.sha256(blob[start:start + cd_length]).digest()[:20]
                raise ValueError('no SHA-256 CodeDirectory')
            at += size
    except (IndexError, struct.error) as error:
        raise ValueError(f'malformed Mach-O: {error}') from error
    raise ValueError('Mach-O is not signed')


def macho_hashes(data):
    if data[:4] == MACHO:
        return {thin_cdhash(data)}
    endian = FAT_MAGICS.get(data[:4])
    if not endian:
        return set()
    try:
        count, = struct.unpack_from(endian + 'I', data, 4)
        if not count:
            raise ValueError('fat Mach-O has no slices')
        hashes = set()
        for at in range(8, 8 + 20 * count, 20):
            offset, size = struct.unpack_from(endian + 'II', data, at + 8)
            hashes.add(thin_cdhash(data[offset:offset + size]))
        return hashes
    except struct.error as error:
        raise ValueError(f'malformed fat Mach-O: {error}') from error


def trust_hashes(path):
    data = Path(path).read_bytes()
    try:
        count, = struct.unpack_from('<I', data)
        hashes = set()
        for offset in struct.unpack_from(f'<{count}I', data, 4):
            version, = struct.unpack_from('<I', data, offset)
            if version != 2:
                raise ValueError(f'version {version} trust module')
            entries, = struct.unpack_from('<I', data, offset + 20)
            hashes.update(data[offset + 24 + 24 * k:offset + 44 + 24 * k] for k in range(entries))
        return hashes
    except struct.error as error:
        raise ValueError(f'{path}: not a version-2 trust cache: {error}') from error


def bundle_rows(staging, kc):
    abi, name, _, _ = plugin_name.kc_definition(kc)
    bundle = name + '.bundle'
    base = f'{GPU_APP_BASE}/{bundle}'
    prefixes = (base + '/', f'{GPU_ADDONS}/{bundle}/')
    os_link = f'{GPU_OS_LINKS}/{bundle}'
    selected = []
    for fields, sums in manifest_rows(staging):
        unit, kind, on, mode, user, group, digest, staged, dest, label = fields
        if not dest.startswith(prefixes) and dest != os_link:
            continue
        if kind not in ('file', 'link') or not re.fullmatch(r'[0-9a-f]{64}', digest) or not safe_relative(staged):
            raise ValueError(f'{dest}: malformed staged plugin row')
        path = Path(staging) / staged
        if path.is_symlink() or not path.is_file() or sums.get(staged) != digest:
            raise ValueError(f'{dest}: staged payload or SHA256SUMS row is missing')
        payload = path.read_bytes()
        if sha(payload) != digest:
            raise ValueError(f'{dest}: staged payload sha256 differs from its manifest row')
        selected.append((fields, payload))
    addons = f'{GPU_ADDONS}/{bundle}'
    required = {
        f'{base}/Contents/Info.plist': 'file',
        f'{base}/Contents/MacOS/NativeAdrenoMetal': 'file',
        f'{base}/Contents/MacOS/libpiano_a830_direct.dylib': 'file',
        f'{base}/Contents/Resources/gpu_bvh.metallib': 'file',
        f'{base}/Contents/_CodeSignature/CodeResources': 'file',
        f'{addons}/Contents/Info.plist': 'file',
        f'{addons}/Contents/MacOS/NativeAdrenoMetal': 'link',
        f'{addons}/Contents/MacOS/libpiano_a830_direct.dylib': 'link',
        f'{addons}/Contents/Resources/gpu_bvh.metallib': 'file',
        os_link: 'link',
    }
    present = {fields[8]: fields[1] for fields, _ in selected}
    missing = sorted(set(required) - set(present))
    if missing:
        raise ValueError(f'{bundle}: required staged rows are absent: {missing}')
    wrong_kind = sorted(dest for dest, kind in required.items() if present[dest] != kind)
    if wrong_kind:
        raise ValueError(f'{bundle}: required app-library/addons rows have the wrong kind: {wrong_kind}')
    marker = f'piano-a830-uc-abi={abi}'.encode()
    for fields, payload in selected:
        if fields[1] == 'file' and fields[8].endswith(('/Contents/MacOS/NativeAdrenoMetal',
                                                       '/Contents/MacOS/libpiano_a830_direct.dylib')) and marker not in payload:
            raise ValueError(f'{fields[8]}: no {marker.decode()} in the staged Mach-O')
    return abi, bundle, selected


def owner(path):
    info = path.lstat()
    return f'{pwd.getpwuid(info.st_uid).pw_name}:{grp.getgrgid(info.st_gid).gr_name}'


def verify(staging, kc, root, trust_cache):
    abi, bundle, selected = bundle_rows(staging, kc)
    trusted = trust_hashes(trust_cache)
    no_chown = os.environ.get('PIANO_USERLAND_NOCHOWN') == '1'
    root = Path(root)
    machos = 0
    for fields, staged_data in selected:
        unit, kind, on, mode, user, group, digest, staged, dest, label = fields
        path = root / dest.lstrip('/')
        if kind == 'link':
            if not path.is_symlink():
                raise ValueError(f'{dest}: not the staged symbolic link')
            target = os.readlink(path)
            if target != staged_data.decode() or sha(target.encode()) != digest:
                raise ValueError(f'{dest}: link target differs from the staged row')
        else:
            if path.is_symlink() or not path.is_file():
                raise ValueError(f'{dest}: missing or not a regular file')
            data = path.read_bytes()
            if sha(data) != digest:
                raise ValueError(f'{dest}: on-disk sha256 differs from the staged row')
            for cdhash in macho_hashes(data):
                machos += 1
                if cdhash not in trusted:
                    raise ValueError(f'{dest}: CDHash {cdhash.hex()} is absent from the new trust cache')
        if stat.S_IMODE(path.lstat().st_mode) != int(mode, 8):
            raise ValueError(f'{dest}: on-disk mode differs from {mode}')
        if not no_chown and owner(path) != f'{user}:{group}':
            raise ValueError(f'{dest}: on-disk owner {owner(path)} differs from {user}:{group}')
    return abi, bundle, len(selected), machos


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--staging', type=Path, required=True, help='the new live/staging directory')
    parser.add_argument('--kc', type=Path, required=True, help='the NEW kernel collection')
    parser.add_argument('--trust-cache', type=Path, required=True, help='the NEW ESP trust cache')
    parser.add_argument('--root', default='/', help='tablet root (a fake root in host tests)')
    parser.add_argument('--revert', nargs=argparse.REMAINDER, required=True,
                        help='existing installer revert command and its arguments')
    args = parser.parse_args(argv)
    try:
        abi, bundle, rows, machos = verify(args.staging, args.kc, args.root, args.trust_cache)
    except (OSError, ValueError, SystemExit) as error:
        print(f'PRE-ESP A830 PLUGIN REFUSED: {error}; reverting the userland, no ESP write', file=sys.stderr)
        if not args.revert:
            print('PRE-ESP A830 PLUGIN REFUSED: empty revert command', file=sys.stderr)
        else:
            result = subprocess.run(['/bin/sh', *args.revert], check=False)
            if result.returncode:
                print(f'PRE-ESP A830 PLUGIN REFUSED: revert failed with status {result.returncode}', file=sys.stderr)
        return 1
    print(f'PRE-ESP A830 PLUGIN PASS: ABI {abi}, {bundle}, {rows} staged rows, {machos} trusted Mach-O CDHashes')
    return 0


if __name__ == '__main__':
    sys.exit(main())
