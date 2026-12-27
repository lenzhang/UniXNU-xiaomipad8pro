#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Minimal Mac-only prebuilt outputs for the Linux build lane (leopc).

Only outputs that no Linux tool makes are cut here: the GPU userland's `.metallib` shaders (Apple's xcrun metal /
metallib) and the signed camera extension package (Apple Development keychain + codesign). Everything else in the GPU
and userland builds is cross-compilable with LLVM/clang 21, Rust, Meson and the MacOSX SDK and is not an input of the
pin digest.

    mac-prebuilt.py status [--pin FILE]       UP-TO-DATE (exit 0) when the Mac-only inputs match the pin, else STALE (1)
    mac-prebuilt.py plan   [--pin FILE]       the digest, inputs, target commands and UP-TO-DATE/STALE; nothing runs
    mac-prebuilt.py cut --version V --out DIR [--only-metallib] [--pin FILE] [--dry-run]
                                             build and pack the deterministic archive + SHA-256 manifest, update the pin
    mac-prebuilt.py fetch --pin FILE --dest DIR (--base-url URL | --local-dir DIR)
                                             verify the manifest, archive and every member, then unpack for Linux

The pin (pins/mac-prebuilt.json) is the single record: input_digest over the sorted Mac-only input file hashes,
archive + manifest names/sha256/bytes, and every archive member's sha256/bytes. `cut` writes it atomically; `fetch`
refuses a manifest that differs from the pin, a hash/size mismatch, an unsafe path, or a missing `.metallib`.
"""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.parse
import urllib.request

REPO = Path(__file__).resolve().parents[2]
DEFAULT_PIN = 'pins/mac-prebuilt.json'
FORMAT = 1
ARCHIVE_PREFIX = 'piano-mac-prebuilt'
SHA256 = re.compile(r'[0-9a-f]{64}')
VERSION = re.compile(r'[0-9A-Za-z][0-9A-Za-z._+-]*')

# The irreducible Mac-only shader outputs: (output name, source, assembler). The metal flags are the ones in
# tooling/metal/direct-a830/meson.build and render/meson.build; generic_private.ll is assembled by llvm-as first.
METAL_FLAGS = ('-std=metal3.1', '-mmacosx-version-min=14.0', '-fno-fast-math')
SHADER_TARGETS = (
    ('tiled_mipmaps', 'tooling/metal/direct-a830/kernels/tiled_mipmaps.metal', 'metal'),
    ('video_codec', 'tooling/metal/direct-a830/kernels/video_codec.metal', 'metal'),
    ('vector_add', 'tooling/metal/direct-a830/kernels/vector_add.metal', 'metal'),
    ('matmul_tiled', 'tooling/metal/direct-a830/kernels/matmul_tiled.metal', 'metal'),
    ('gaussian_blur', 'tooling/metal/direct-a830/kernels/gaussian_blur.metal', 'metal'),
    ('parallel_reduce', 'tooling/metal/direct-a830/kernels/parallel_reduce.metal', 'metal'),
    ('phase2_compute', 'tooling/metal/direct-a830/kernels/phase2_compute.metal', 'metal'),
    ('phase2_textures', 'tooling/metal/direct-a830/kernels/phase2_textures.metal', 'metal'),
    ('gb71_compute', 'tooling/metal/direct-a830/kernels/gb71_compute.metal', 'metal'),
    ('generate_mipmaps', 'tooling/metal/direct-a830/kernels/generate_mipmaps.metal', 'metal'),
    ('generic_private', 'tooling/metal/direct-a830/kernels/generic_private.ll', 'llvm'),
    ('intersector', 'tooling/metal/direct-a830/rt/intersector.metal', 'metal'),
    ('gpu_bvh', 'tooling/metal/direct-a830/rt/gpu_bvh_kernels.metal', 'metal'),
    ('DirectScanoutKernels', 'tooling/metal/direct-a830/present/DirectScanoutKernels.metal', 'metal'),
    ('DirectRenderTests', 'tooling/metal/direct-a830/render/DirectRenderTests.metal', 'metal'),
)
REQUIRED_METALLIBS = tuple(f'metallib/{name}.metallib' for name, _, _ in SHADER_TARGETS)
SHADER_INPUTS = frozenset(
    [source for _, source, _ in SHADER_TARGETS]
    + ['tooling/metal/direct-a830/kernels/video_codec.h', 'tooling/metal/direct-a830/rt/gpu_bvh.hpp'])
CAMERA_INPUTS = frozenset([
    'tooling/camera/extension/package-camera.py',
    'tooling/camera/extension/PianoCameraExtension.m',
    'tooling/camera/extension/PianoCameraApp.m',
    'tooling/camera/extension/PianoCameraCapture.m',
    'tooling/camera/extension/PianoPreview.m',
    'tooling/camera/extension/PianoPreview.h',
    'tooling/camera/extension/CameraAntiBanding.h',
    'tooling/camera/extension/CameraLiveParallel.h',
    'tooling/camera/extension/CameraOutput.h',
    'tooling/camera/extension/Devices.h',
    'tooling/camera/CameraLiveIsp.h',
    'tooling/camera/CameraIspPolish.h',
    'package/PianoCamera/CameraIsp.h',
    'package/PianoCamera/PianoCameraABI.h',
])
BUILD_INPUTS = frozenset([
    'tooling/metal/direct-a830/build.sh',
    'tooling/metal/direct-a830/build-air.sh',
    'tooling/metal/direct-a830/meson.build',
    'tooling/metal/direct-a830/render/meson.build',
    'tooling/metal/c179/relink-plugin.sh',
    'tooling/metal/c179/direct/bundle-build.sh',
])
MAC_INPUTS = tuple(sorted(SHADER_INPUTS | CAMERA_INPUTS | BUILD_INPUTS))


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def input_hashes(repo=REPO):
    """The SHA-256 of every irreducible Mac-only input; nothing else in the tree is read."""
    hashes = {}
    for rel in MAC_INPUTS:
        path = Path(repo) / rel
        if not path.is_file():
            raise FileNotFoundError(rel)
        hashes[rel] = sha256_file(path)
    return hashes


def digest_inputs(hashes):
    """Deterministic digest of the sorted relative path + file SHA-256 map."""
    state = hashlib.sha256()
    for rel in sorted(hashes):
        state.update(rel.encode('utf-8') + b'\0' + str(hashes[rel]).encode('ascii') + b'\n')
    return state.hexdigest()


def resolve_pin(arg):
    return Path(arg).resolve() if arg else REPO / DEFAULT_PIN


def load_pin(path):
    try:
        data = json.loads(Path(path).read_text())
    except (OSError, ValueError) as error:
        raise ValueError(f'{path}: cannot read pin: {error}') from error
    if data.get('format') != FORMAT:
        raise ValueError(f'{path}: unsupported pin format {data.get("format")!r}')
    return data


def pin_matches(pin, hashes, digest):
    return (isinstance(pin.get('archive'), dict) and isinstance(pin.get('manifest'), dict)
            and pin.get('input_digest') == digest and pin.get('inputs') == hashes)


def changed_inputs(pin, hashes):
    old = pin.get('inputs') if isinstance(pin.get('inputs'), dict) else {}
    return sorted(rel for rel in set(old) | set(hashes) if old.get(rel) != hashes.get(rel))


def llvm_as():
    if os.environ.get('LLVM_AS'):
        return os.environ['LLVM_AS']
    found = shutil.which('llvm-as')
    if found:
        return found
    for candidate in ('/opt/homebrew/opt/llvm/bin/llvm-as', '/usr/local/opt/llvm/bin/llvm-as'):
        if os.access(candidate, os.X_OK):
            return candidate
    raise SystemExit('llvm-as not found (install LLVM or set LLVM_AS)')


def shader_commands(name, source_rel, kind, air, metallib):
    """The exact argv for one .metallib: Apple metal + metallib, or llvm-as + Apple metallib."""
    source = str(REPO / source_rel)
    if kind == 'metal':
        return [['xcrun', '-sdk', 'macosx', 'metal', *METAL_FLAGS, '-c', source, '-o', str(air)],
                ['xcrun', '-sdk', 'macosx', 'metallib', str(air), '-o', str(metallib)]]
    if kind == 'llvm':
        return [[llvm_as(), source, '-o', str(air)],
                ['xcrun', '-sdk', 'macosx', 'metallib', str(air), '-o', str(metallib)]]
    raise ValueError(f'{name}: unknown shader kind {kind!r}')


def camera_command(package):
    return [sys.executable, str(REPO / 'tooling/camera/extension/package-camera.py'), str(package)]


def run(argv):
    subprocess.run(argv, check=True)


def member_mode(arcname):
    if arcname.startswith('camera/') and '/Contents/MacOS/' in arcname:
        return 0o755
    return 0o644


def write_tar(tar_path, items):
    """Deterministic tar: sorted names, mtime/uid/gid zero, root owner, normalized modes, regular files only."""
    seen = set()
    with tarfile.open(tar_path, 'w') as tar:
        for arcname, path in sorted(items, key=lambda item: item[0]):
            rel = PurePosixPath(arcname)
            if arcname in seen:
                raise ValueError(f'duplicate archive member: {arcname}')
            if arcname.startswith('/') or '..' in rel.parts or not rel.parts or rel.as_posix() != arcname:
                raise ValueError(f'unsafe archive member path: {arcname!r}')
            seen.add(arcname)
            info = tarfile.TarInfo(arcname)
            info.size = path.stat().st_size
            info.mtime = 0
            info.uid = info.gid = 0
            info.uname = info.gname = 'root'
            info.mode = member_mode(arcname)
            with path.open('rb') as stream:
                tar.addfile(info, stream)


def write_archive(items, archive_path, zstd):
    """Write the deterministic tar as .tar.zst (when zstd exists) or .tar.gz."""
    tar_path = archive_path.with_name(archive_path.name + '.tar')
    write_tar(tar_path, items)
    if zstd:
        run([zstd, '-q', '-15', '--threads=0', '-f', str(tar_path), '-o', str(archive_path)])
    else:
        with archive_path.open('wb') as raw:
            with gzip.GzipFile(filename='', mode='wb', fileobj=raw, mtime=0, compresslevel=9) as gz:
                with tar_path.open('rb') as stream:
                    shutil.copyfileobj(stream, gz)
    tar_path.unlink()


def planned_lines(targets, work_label=ARCHIVE_PREFIX + '-work'):
    lines = []
    if 'metallib' in targets:
        for name, source_rel, kind in SHADER_TARGETS:
            air = f'{work_label}/{name}.air'
            lib = f'{work_label}/metallib/{name}.metallib'
            lines.extend(shlex.join(argv) for argv in shader_commands(name, source_rel, kind, air, lib))
            lines.append(f'out metallib/{name}.metallib')
    if 'camera' in targets:
        lines.append(shlex.join(camera_command(f'{work_label}/camera-package')))
        lines.append('out camera/PianoCamera.app camera/PianoCameraCapture.app camera/cdhashes.json')
    return lines


def command_status(args):
    pin_path = resolve_pin(args.pin)
    hashes = input_hashes()
    digest = digest_inputs(hashes)
    if not pin_path.is_file():
        print(f'STALE version=none digest={digest} changed=no-pin')
        return 1
    pin = load_pin(pin_path)
    if pin_matches(pin, hashes, digest):
        print(f'UP-TO-DATE version={pin["version"]} digest={digest} targets={",".join(pin["targets"])}')
        return 0
    changed = changed_inputs(pin, hashes)
    print(f'STALE version={pin.get("version")} digest={digest} changed={",".join(changed) or "pin-record"}')
    return 1


def command_plan(args):
    pin_path = resolve_pin(args.pin)
    hashes = input_hashes()
    digest = digest_inputs(hashes)
    print(f'digest {digest}')
    for rel in MAC_INPUTS:
        print(f'input {rel} {hashes[rel]}')
    for line in planned_lines(('metallib', 'camera')):
        print(f'plan {line}')
    if pin_path.is_file():
        pin = load_pin(pin_path)
        if pin_matches(pin, hashes, digest):
            print(f'UP-TO-DATE version={pin["version"]} digest={digest} targets={",".join(pin["targets"])}')
            return 0
        changed = changed_inputs(pin, hashes)
        print(f'STALE version={pin.get("version")} digest={digest} changed={",".join(changed) or "pin-record"}')
        return 1
    print(f'STALE version=none digest={digest} changed=no-pin')
    return 1


def write_pin(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.tmp')
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')
    tmp.replace(path)


def command_cut(args):
    version = args.version
    if not VERSION.fullmatch(version):
        raise ValueError(f'bad version {version!r}')
    pin_path = resolve_pin(args.pin)
    out = args.out.resolve()
    hashes = input_hashes()
    digest = digest_inputs(hashes)
    targets = ['metallib'] if args.only_metallib else ['metallib', 'camera']
    if args.dry_run:
        print(f'digest {digest}')
        print(f'cut version={version} digest={digest} targets={",".join(targets)} out={out}')
        for line in planned_lines(targets):
            print(f'plan {line}')
        return 0

    out.mkdir(parents=True, exist_ok=True)
    items = []
    with tempfile.TemporaryDirectory(dir=out, prefix='.cut-') as tmp_name:
        tmp = Path(tmp_name)
        if 'metallib' in targets:
            for name, source_rel, kind in SHADER_TARGETS:
                air = tmp / f'{name}.air'
                lib = tmp / 'metallib' / f'{name}.metallib'
                lib.parent.mkdir(parents=True, exist_ok=True)
                for argv in shader_commands(name, source_rel, kind, air, lib):
                    run(argv)
                if not lib.is_file() or lib.stat().st_size == 0:
                    raise ValueError(f'{name}: metallib build made no {lib.name}')
                items.append((f'metallib/{name}.metallib', lib))
        if 'camera' in targets:
            package = tmp / 'camera-package'
            run(camera_command(package))
            if not package.is_dir():
                raise ValueError(f'package-camera.py made no {package}')
            for path in sorted(package.rglob('*')):
                if path.is_file():
                    items.append((f'camera/{path.relative_to(package).as_posix()}', path))
        if not items:
            raise ValueError('cut made no members')
        items.sort(key=lambda item: item[0])
        members = {arc: {'sha256': sha256_file(path), 'bytes': path.stat().st_size} for arc, path in items}
        zstd = shutil.which('zstd')
        suffix = '.tar.zst' if zstd else '.tar.gz'
        archive_name = f'{ARCHIVE_PREFIX}-{version}{suffix}'
        manifest_name = f'{ARCHIVE_PREFIX}-{version}.manifest.json'
        archive_path = out / archive_name
        tmp_archive = tmp / archive_name
        write_archive(items, tmp_archive, zstd)
        tmp_archive.replace(archive_path)
        record = {
            'format': FORMAT,
            'version': version,
            'targets': targets,
            'input_digest': digest,
            'inputs': hashes,
            'archive': {'filename': archive_name, 'sha256': sha256_file(archive_path),
                        'bytes': archive_path.stat().st_size},
            'members': members,
        }
        manifest_bytes = (json.dumps(record, indent=2, sort_keys=True) + '\n').encode()
        manifest_path = out / manifest_name
        manifest_path.write_bytes(manifest_bytes)
        sums = {archive_name: record['archive']['sha256'], manifest_name: sha256_bytes(manifest_bytes)}
        (out / 'SHA256SUMS').write_text(''.join(f'{sums[name]}  {name}\n' for name in sorted(sums)))
        pin = dict(record)
        pin['manifest'] = {'filename': manifest_name, 'sha256': sha256_bytes(manifest_bytes),
                           'bytes': len(manifest_bytes)}
        write_pin(pin_path, pin)
    print(f'cut {archive_path} sha256={pin["archive"]["sha256"]} members={len(members)} targets={",".join(targets)}')
    return 0


def safe_member_name(name):
    if not isinstance(name, str) or not name:
        return False
    rel = PurePosixPath(name)
    return bool(rel.parts) and not rel.is_absolute() and '..' not in rel.parts and rel.as_posix() == name


def validate_pin(pin):
    if not isinstance(pin.get('inputs'), dict) or not pin['inputs']:
        raise ValueError('pin has no inputs')
    for rel, digest in pin['inputs'].items():
        if not isinstance(rel, str) or not isinstance(digest, str) or not SHA256.fullmatch(digest):
            raise ValueError(f'pin has a bad input hash for {rel!r}')
    if pin.get('input_digest') != digest_inputs(pin['inputs']):
        raise ValueError('pin input_digest does not match its inputs')
    if not isinstance(pin.get('version'), str) or not VERSION.fullmatch(pin['version']):
        raise ValueError(f'pin has a bad version {pin.get("version")!r}')
    targets = pin.get('targets')
    if not isinstance(targets, list) or not targets or not set(targets) <= {'metallib', 'camera'}:
        raise ValueError(f'pin has bad targets {targets!r}')
    for part in ('archive', 'manifest'):
        entry = pin.get(part)
        if (not isinstance(entry, dict) or not safe_member_name(entry.get('filename'))
                or not isinstance(entry.get('sha256'), str) or not SHA256.fullmatch(entry['sha256'])
                or not isinstance(entry.get('bytes'), int) or entry['bytes'] < 0):
            raise ValueError(f'pin has a bad {part} entry')
    members = pin.get('members')
    if not isinstance(members, dict) or not members:
        raise ValueError('pin has no members')
    for name, entry in members.items():
        if (not isinstance(name, str) or not name or not isinstance(entry, dict)
                or not isinstance(entry.get('sha256'), str) or not SHA256.fullmatch(entry['sha256'])
                or not isinstance(entry.get('bytes'), int) or entry['bytes'] < 0):
            raise ValueError(f'pin has a bad member {name!r}')


def fetch_file(filename, dest, args):
    if args.local_dir is not None:
        source = args.local_dir.resolve() / filename
        if not source.is_file():
            raise ValueError(f'missing {source}')
        shutil.copyfile(source, dest)
    else:
        url = args.base_url.rstrip('/') + '/' + urllib.parse.quote(filename)
        try:
            with urllib.request.urlopen(url, timeout=60) as stream, dest.open('wb') as out:
                shutil.copyfileobj(stream, out)
        except OSError as error:
            raise ValueError(f'failed to fetch {url}: {error}') from error
    return dest


def verify_file(path, entry, label):
    size = path.stat().st_size
    if size != entry['bytes']:
        raise ValueError(f'{label}: size {size} != pinned {entry["bytes"]}')
    digest = sha256_file(path)
    if digest != entry['sha256']:
        raise ValueError(f'{label}: SHA-256 {digest} != pinned {entry["sha256"]}')


def unpack_tar(archive_path, filename, work):
    tar_path = work / 'archive.tar'
    if filename.endswith('.tar.zst'):
        zstd = shutil.which('zstd')
        if not zstd:
            raise ValueError(f'zstd is required to read {filename}')
        run([zstd, '-d', '-q', '-f', str(archive_path), '-o', str(tar_path)])
    elif filename.endswith(('.tar.gz', '.tgz')):
        with gzip.open(archive_path, 'rb') as stream, tar_path.open('wb') as out:
            shutil.copyfileobj(stream, out)
    else:
        raise ValueError(f'unsupported archive name: {filename}')
    return tar_path


def read_members(tar_path, expected, targets):
    found = {}
    with tarfile.open(tar_path, 'r') as tar:
        for member in tar.getmembers():
            name = member.name
            if not safe_member_name(name):
                raise ValueError(f'unsafe archive path: {name!r}')
            if member.isdir():
                continue
            if not member.isfile() or member.islnk() or member.issym():
                raise ValueError(f'unsupported archive entry: {name!r}')
            if name in found:
                raise ValueError(f'duplicate archive member: {name!r}')
            if name not in expected:
                raise ValueError(f'archive member not in manifest: {name!r}')
            with tar.extractfile(member) as stream:
                data = stream.read()
            want = expected[name]
            if len(data) != want['bytes']:
                raise ValueError(f'{name}: size {len(data)} != {want["bytes"]}')
            if sha256_bytes(data) != want['sha256']:
                raise ValueError(f'{name}: SHA-256 mismatch')
            if name.endswith('.metallib') and not data:
                raise ValueError(f'{name}: missing .metallib bytes')
            found[name] = (data, member.mode & 0o777)
    missing_libs = [name for name in REQUIRED_METALLIBS if name not in found]
    if missing_libs:
        raise ValueError(f'missing .metallib: {", ".join(missing_libs)}')
    missing = [name for name in expected if name not in found]
    if missing:
        raise ValueError(f'missing archive members: {", ".join(missing)}')
    if 'camera' in targets and 'camera/cdhashes.json' not in found:
        raise ValueError('missing camera/cdhashes.json')
    return found


def extract_members(found, dest):
    dest = dest.resolve()
    dest.mkdir(parents=True, exist_ok=True)
    for name in sorted(found):
        data, mode = found[name]
        target = dest / PurePosixPath(name)
        if not target.resolve().is_relative_to(dest):
            raise ValueError(f'archive path escapes destination: {name}')
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.is_symlink() or target.exists():
            if target.is_dir():
                raise ValueError(f'{name}: destination is a directory')
            target.unlink()
        target.write_bytes(data)
        target.chmod(mode or 0o644)


def command_fetch(args):
    pin_path = args.pin.resolve()
    pin = load_pin(pin_path)
    validate_pin(pin)
    dest = args.dest.resolve()
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.mac-prebuilt-fetch-', dir=dest.parent) as tmp_name:
        tmp = Path(tmp_name)
        manifest_path = fetch_file(pin['manifest']['filename'], tmp / 'manifest.json', args)
        verify_file(manifest_path, pin['manifest'], 'manifest')
        manifest = json.loads(manifest_path.read_bytes())
        if manifest != {key: value for key, value in pin.items() if key != 'manifest'}:
            raise ValueError('manifest content differs from the pin record')
        archive_path = fetch_file(pin['archive']['filename'], tmp / 'archive', args)
        verify_file(archive_path, pin['archive'], pin['archive']['filename'])
        tar_path = unpack_tar(archive_path, pin['archive']['filename'], tmp)
        found = read_members(tar_path, manifest['members'], manifest['targets'])
        extract_members(found, dest)
    print(f'fetched version={manifest["version"]} digest={manifest["input_digest"]} '
          f'destination={dest} files={len(found)}')
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    status = sub.add_parser('status', help='UP-TO-DATE when the Mac-only inputs match the pin')
    status.add_argument('--pin', metavar='FILE')
    plan = sub.add_parser('plan', help='print the digest, inputs, commands and status; run nothing')
    plan.add_argument('--pin', metavar='FILE')
    cut = sub.add_parser('cut', help='build and pack the minimal Mac-only artifact; update the pin')
    cut.add_argument('--version', required=True, metavar='V')
    cut.add_argument('--out', required=True, type=Path, metavar='DIR')
    cut.add_argument('--only-metallib', action='store_true')
    cut.add_argument('--pin', metavar='FILE')
    cut.add_argument('--dry-run', action='store_true')
    fetch = sub.add_parser('fetch', help='verify a pinned archive and unpack it for the Linux lane')
    fetch.add_argument('--pin', required=True, type=Path, metavar='FILE')
    fetch.add_argument('--dest', required=True, type=Path, metavar='DIR')
    source = fetch.add_mutually_exclusive_group(required=True)
    source.add_argument('--base-url', metavar='URL')
    source.add_argument('--local-dir', type=Path, metavar='DIR')
    args = parser.parse_args(argv)
    try:
        return {'status': command_status, 'plan': command_plan, 'cut': command_cut,
                'fetch': command_fetch}[args.command](args)
    except (ValueError, FileNotFoundError, subprocess.CalledProcessError) as error:
        print(f'mac-prebuilt: {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
