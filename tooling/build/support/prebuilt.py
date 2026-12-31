#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build-support/prebuilt.py. The archives hold
# this repository's products: the kernel, the kext objects, the desktop's programs and what boot_a and a new system start from.
"""Pack, verify and unpack a release's prebuilt archives (docs/maintenance-release.md).

  kernel     kernel/kernel.macho and its build record
  kexts      native-kexts/NAME/: the objects of each driver and objects.json, their link order; the tablet links them (collection.py)
  userland   userland/: the GPU's Metal bundle, and the package macOS's own updater installs
  setup      setup/: tooling/installer/release_files.py

assembly.py unpacks kernel, kexts and setup on the tablet. tooling/release/pack-maint-release.py makes a release of them."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import shutil
import struct
import subprocess
import tarfile
import tempfile

REPO = Path(__file__).resolve().parents[3]
MANIFEST_FORMAT = 1
MANIFEST_NAME = 'prebuilt-manifest.json'
SUMS_NAME = 'PREBUILT-SHA256SUMS'
ARCHIVE_NAMES = {
    'kernel': 'piano-prebuilt-kernel.tar.zst',
    'kexts': 'piano-prebuilt-kexts.tar.zst',
    'userland': 'piano-prebuilt-userland.tar.zst',
    'setup': 'piano-prebuilt-setup.tar.zst',
}
FOLDERS = {'kernel': 'kernel', 'kexts': 'native-kexts', 'userland': 'userland', 'setup': 'setup'}   # of each archive, its one folder
INSTALLER_NAME = 'installer.img'
KERNEL, RECORD = 'kernel/kernel.macho', 'kernel/kernel.build-record.json'
DEFAULT_RELEASE_BASE = 'https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download'

FORBIDDEN_KERNEL_MARKERS = (
    b'libclang_rt.cc_kext',
    b'LLVM_PROFILE_FILE',
    b'___llvm_profile_register_function',
    b'lprofGetHostName',
)


def sha256_file(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def _zstd(*args):
    subprocess.run(['zstd', '-q', *map(str, args)], check=True)


def _write_deterministic_tar(tar_path, items):
    """Write a deterministic tar from (arcname, src_path, mode_override_or_None) tuples."""
    seen = set()
    with tarfile.open(tar_path, 'w') as tar:
        for arcname, src, mode_override in sorted(items, key=lambda x: x[0]):
            norm = PurePosixPath(arcname).as_posix()
            if norm in seen:
                raise ValueError(f'Duplicate archive member: {norm}')
            if norm.startswith('/') or '..' in PurePosixPath(norm).parts or norm in ('', '.'):
                raise ValueError(f'Unsafe archive member path: {arcname}')
            seen.add(norm)
            src = Path(src)
            info = tarfile.TarInfo(norm)
            info.uid = info.gid = info.mtime = 0
            info.uname = info.gname = 'root'
            if src.is_symlink():
                target = os.readlink(src)
                if target.startswith('/') or '..' in PurePosixPath(target).parts:
                    raise ValueError(f'Unsafe symlink target in archive ({norm} -> {target})')
                info.type = tarfile.SYMTYPE
                info.linkname = target
                info.mode = 0o777
                tar.addfile(info)
            else:
                st = src.stat()
                info.size = st.st_size
                # A file restored from the cache is private; one just built has the umask's mode. The archive says neither.
                info.mode = mode_override if mode_override is not None else (0o755 if st.st_mode & 0o100 else 0o644)
                with src.open('rb') as stream:
                    tar.addfile(info, stream)


def _pack_tar_zst(items, dest_zst):
    dest_zst = Path(dest_zst).resolve()
    dest_zst.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest_zst.parent, prefix='.pack-zst-') as tmp:
        tmp_dir = Path(tmp)
        tar_path = tmp_dir / 'archive.tar'
        out_zst = tmp_dir / dest_zst.name
        _write_deterministic_tar(tar_path, items)
        _zstd('-15', '--threads=0', '-f', tar_path, '-o', out_zst)
        out_zst.replace(dest_zst)


def _safe_extract_tar(tar_path, dest_root):
    dest_root = Path(dest_root).resolve()
    dest_root.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path, 'r') as tar:
        members = tar.getmembers()
        for member in members:
            rel = PurePosixPath(member.name)
            if rel.is_absolute() or '..' in rel.parts or not rel.parts:
                raise ValueError(f'Unsafe archive path: {member.name}')
            if member.isdev() or member.isfifo() or member.islnk():
                raise ValueError(f'Unsupported archive entry type: {member.name}')
            if member.issym():
                link = PurePosixPath(member.linkname)
                if link.is_absolute() or '..' in link.parts:
                    raise ValueError(f'Unsafe symlink in archive: {member.name} -> {member.linkname}')
                resolved = (dest_root / rel.parent / link).resolve()
                if not resolved.is_relative_to(dest_root):
                    raise ValueError(f'Symlink escapes extraction root: {member.name} -> {member.linkname}')
        for member in members:
            rel = PurePosixPath(member.name)
            parent = (dest_root / rel.parent).resolve()
            if not parent.is_relative_to(dest_root):
                raise ValueError(f'Extraction path escapes root: {member.name}')
            target = parent / rel.name
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.issym():
                target.parent.mkdir(parents=True, exist_ok=True)
                if target.is_symlink() or target.exists():
                    target.unlink()
                target.symlink_to(member.linkname)
            elif member.isfile():
                target.parent.mkdir(parents=True, exist_ok=True)
                if target.is_symlink() or target.exists():
                    target.unlink()
                with tar.extractfile(member) as src, target.open('wb') as dst:
                    shutil.copyfileobj(src, dst)
                target.chmod(member.mode & 0o777)


def _version():
    return (REPO / 'VERSION').read_text().strip()


def _collect_dir_items(src_dir, arc_prefix):
    src_dir = Path(src_dir)
    return [(f'{arc_prefix}/{path.relative_to(src_dir).as_posix()}', path, None)
            for path in sorted(src_dir.rglob('*')) if path.is_symlink() or not path.is_dir()]


def write_sums(dist):
    """PREBUILT-SHA256SUMS over the files of a release in DIST. The installation environment carries the archives' lines
    (tooling/installer/build-environment --prebuilt-sums), so installer.img is made after them and listed last."""
    names = sorted([MANIFEST_NAME, *ARCHIVE_NAMES.values()]) + ([INSTALLER_NAME] if (dist / INSTALLER_NAME).is_file() else [])
    (dist / SUMS_NAME).write_text(''.join(f'{sha256_file(dist / name)}  {name}\n' for name in names))
    return dist / SUMS_NAME


def pack(output, dist, revision, roles=tuple(ARCHIVE_NAMES)):
    """Pack the archives of ROLES from OUTPUT (FOLDERS) into DIST; with all of them, their manifest and sums too."""
    output, dist = Path(output).resolve(), Path(dist).resolve()
    dist.mkdir(parents=True, exist_ok=True)
    for role in roles:
        if not (items := _collect_dir_items(output / FOLDERS[role], FOLDERS[role])):
            raise ValueError(f'nothing to pack in {output / FOLDERS[role]}')
        _pack_tar_zst(items, dist / ARCHIVE_NAMES[role])
    if set(roles) == set(ARCHIVE_NAMES):
        seal(dist, revision)
    return dist


def seal(dist, revision):
    """The manifest and the sums of the four archives in DIST."""
    board = runpy.run_path(str(REPO / 'tooling/build/board.py'))
    remote_uefi = []
    setup_path = dist / ARCHIVE_NAMES['setup']
    if setup_path.is_file():
        with setup_path.open('rb') as stream:
            magic = stream.read(4)
        setup_members = read_archive(setup_path) if magic == b'(\xb5/\xfd' else {}
        if 'setup/uefi.img' not in setup_members and 'setup/uefi.recipe.json' in setup_members:
            recipe = json.loads(setup_members['setup/uefi.recipe.json'].decode('utf-8'))
            seen_sha = set()
            for row in recipe.get('files', ()):
                base_url = recipe['sources'][row['source']]
                if not base_url.startswith('tablet://stock') and row['sha256'] not in seen_sha:
                    seen_sha.add(row['sha256'])
                    remote_uefi.append(dict(url=f"{base_url}/{row['path']}", sha256=row['sha256'], bytes=int(row['bytes'])))
    manifest = dict(format=MANIFEST_FORMAT, version=_version(), commit=revision, os_profile=board['CONFIG']['board']['os_profile'],
                    archives={role: dict(filename=name, bytes=(dist / name).stat().st_size, sha256=sha256_file(dist / name))
                              for role, name in ARCHIVE_NAMES.items()},
                    remote_uefi=remote_uefi,
                    remote_apple=_module('apple_pieces', 'tooling/build/support/apple_pieces.py').rows())   # ranges of Apple's IPSW, no bytes
    (dist / MANIFEST_NAME).write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
    return write_sums(dist)


def _verify_clean_kernel_macho(name, data, violations):
    if len(data) < 32:
        violations.append(f'{name}: truncated Mach-O header')
        return
    magic, cputype, _cpusubtype, filetype, ncmds, sizeofcmds, _flags, _reserved = struct.unpack_from('<8I', data, 0)
    if magic != 0xfeedfacf or cputype != 0x0100000c or filetype != 2:
        violations.append(f'{name}: expected arm64 MH_EXECUTE Mach-O, got magic={magic:#x} cpu={cputype:#x} type={filetype}')
        return
    off = 32
    end = min(len(data), 32 + sizeofcmds)
    for _ in range(ncmds):
        if off + 8 > end:
            violations.append(f'{name}: truncated load command table')
            break
        cmd, cmdsize = struct.unpack_from('<II', data, off)
        if cmdsize < 8 or off + cmdsize > end:
            violations.append(f'{name}: malformed load command size')
            break
        if cmd == 0x19:  # LC_SEGMENT_64
            if off + 72 > end:
                violations.append(f'{name}: truncated LC_SEGMENT_64')
                break
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            sect_off = off + 72
            for _ in range(nsects):
                if sect_off + 80 > off + cmdsize:
                    break
                sectname = data[sect_off:sect_off + 16].split(b'\0', 1)[0].decode('ascii', 'replace')
                size = struct.unpack_from('<Q', data, sect_off + 40)[0]
                # This kernel has the sections in every build, all empty; only their content is the runtime's.
                if sectname.startswith('__llvm_prf_') and size:
                    violations.append(f'{name}: contains Apple compiler-rt PGO section {sectname!r}')
                sect_off += 80
        off += cmdsize
    for marker in FORBIDDEN_KERNEL_MARKERS:
        if marker in data:
            violations.append(f'{name}: contains forbidden Apple runtime marker {marker.decode()!r}')


def _module(name, relative):
    spec = importlib.util.spec_from_file_location(name, REPO / relative)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _verify_kexts(filename, members, violations):
    """MEMBERS: {name: bytes}. Every driver this checkout links, its objects and nothing else, and none with a vendor image."""
    board = runpy.run_path(str(REPO / 'tooling/build/board.py'))
    wanted, listed = set(), set()
    pins_in = _module('run_time_firmware', 'tooling/persist/firmware.py').pins_in
    for spec in board['GROUPS'].values():
        for module in spec['modules']:
            if module not in board['MODULES']:
                continue
            wanted.add(module)
            listing = f'native-kexts/{module}/objects.json'
            if listing not in members:
                violations.append(f'{filename}: missing {listing}')
                continue
            listed.add(listing)
            for name in json.loads(members[listing]):
                listed.add(f'native-kexts/{module}/{name}')
                if '/' in name:
                    violations.append(f'{filename}: {listing} names an object outside its directory: {name!r}')
                elif f'native-kexts/{module}/{name}' not in members:
                    violations.append(f'{filename}: missing object {name} referenced by {listing}')
        for image in spec.get('firmware', []):
            # The release build leaves the image out, and says so with a zero size (or with no definition at all).
            name = f'native-kexts/{image["module"]}/{image["unit"]}.o'
            if len(members.get(name, b'')) > 4096:
                violations.append(f'{filename}: {name} ({len(members[name])} bytes) holds a vendor image')
    # The tablet links the whole list: a driver in no group is one a release forgets.
    if forgotten := sorted(set(board['MODULES']) - set(board['STACK']) - wanted):
        violations.append(f'{filename}: drivers no group of modules.toml has: {forgotten}')
    for name, data in members.items():
        if name.endswith('.o') and any(pin['private'] for pin in pins_in(data)):
            violations.append(f'{filename}: {name} asks for a file only its builder has')
    others = {PurePosixPath(name).parts[1] for name in members if name.startswith('native-kexts/')} - wanted
    if others:
        violations.append(f'{filename}: kexts the board does not link: {sorted(others)}')
    if strays := sorted(set(members) - listed):
        violations.append(f'{filename}: not an object of a driver: {strays[:10]}')


def _verify_userland(filename, members, setup, abi, violations):
    """The Metal bundle is the one the kernel's driver names, and the package is the setup archive's."""
    seed = _module('userland_seed', 'tooling/installer/userland_seed.py')
    bundle = f'NativeAdrenoMetal{abi if abi > 5 else ""}.bundle'
    if f'userland/{bundle}/Contents/Info.plist' not in members:
        violations.append(f'{filename}: no {bundle}, which the driver\'s ABI {abi} asks for')
    for name in (seed.PACKAGE, seed.APPLY):
        if members.get(f'userland/{name}') != setup.get(f'setup/{name}'):
            violations.append(f'{filename}: {name} is not the setup archive\'s')
    known = {PurePosixPath(name).parts[1] for name in members}
    if others := sorted(known - {bundle, seed.PACKAGE, seed.APPLY}):
        violations.append(f'{filename}: neither the package nor the Metal bundle: {others[:10]}')


def read_archive(path, violations=None):
    """{member: bytes} of an archive's files. An entry that could leave the folder it is unpacked in is a violation."""
    found, bad = {}, [] if violations is None else violations
    with tempfile.TemporaryDirectory(prefix='.verify-prebuilt-') as tmp:
        plain = Path(tmp) / 'archive.tar'
        _zstd('-d', '-f', path, '-o', plain)
        with tarfile.open(plain) as tar:
            for member in tar:
                rel = PurePosixPath(member.name)
                if rel.is_absolute() or '..' in rel.parts or not rel.parts:
                    bad.append(f'{path.name}: unsafe member path {member.name!r}')
                elif member.isdev() or member.isfifo() or member.islnk():
                    bad.append(f'{path.name}: forbidden entry kind {member.name!r}')
                elif member.issym() and (member.linkname.startswith('/') or '..' in PurePosixPath(member.linkname).parts):
                    bad.append(f'{path.name}: unsafe symlink {member.name!r} -> {member.linkname!r}')
                elif member.isfile():
                    found[member.name] = tar.extractfile(member).read()
    if bad and violations is None:
        raise ValueError('; '.join(bad))
    return found


def _verify_sums(dist, names, violations):
    """PREBUILT-SHA256SUMS covers exactly NAMES, with their digests; the manifest says the same of the archives."""
    sums = {}
    for line in (dist / SUMS_NAME).read_text().splitlines():
        if match := re.fullmatch(r'([0-9a-f]{64})  (.+)', line):
            sums[match[2]] = match[1]
        else:
            violations.append(f'Malformed line in {SUMS_NAME}: {line!r}')
    if set(sums) != set(names):
        violations.append(f'{SUMS_NAME} file set mismatch: got {sorted(sums)}, expected {sorted(names)}')
    for name in sorted(set(names) & set(sums)):
        if not (dist / name).is_file():
            violations.append(f'Missing file listed in {SUMS_NAME}: {name}')
        elif sha256_file(dist / name) != sums[name]:
            violations.append(f'SHA-256 mismatch for {name}')
    manifest = json.loads((dist / MANIFEST_NAME).read_text())
    if manifest.get('format') != MANIFEST_FORMAT:
        violations.append(f'Unsupported manifest format: {manifest.get("format")!r}')
    want = {role: dict(filename=name, bytes=(dist / name).stat().st_size, sha256=sums.get(name))
            for role, name in ARCHIVE_NAMES.items() if (dist / name).is_file()}
    if manifest.get('archives') != want:
        violations.append('the manifest\'s archives are not these')
    return manifest


def verify_clean_prebuilt(dist, installer=True):
    """The gate of a release: its files are whole, what the tablet's installer takes, and hold nothing of Apple's, of the vendor's or
    of a person's (guard.py). INSTALLER: False before installer.img is made, which has these archives' digests in it."""
    dist, violations = Path(dist).resolve(), []
    for name in (MANIFEST_NAME, SUMS_NAME):
        if not (dist / name).is_file():
            raise ValueError(f'Missing {name} in {dist}')
    manifest = _verify_sums(dist, [MANIFEST_NAME, *ARCHIVE_NAMES.values(), *([INSTALLER_NAME] if installer else [])], violations)
    if violations:
        raise ValueError('Prebuilt compliance gate failed:\n  - ' + '\n  - '.join(violations))
    guard = _module('release_guard', 'tooling/build/support/guard.py').Guard()
    held = {role: read_archive(dist / name, violations) for role, name in ARCHIVE_NAMES.items()}
    for role, members in held.items():
        filename = ARCHIVE_NAMES[role]
        if others := sorted(name for name in members if PurePosixPath(name).parts[0] != FOLDERS[role]):
            violations.append(f'{filename}: outside {FOLDERS[role]}/: {others[:10]}')
        for name, data in members.items():
            violations += [f'{filename}: {problem}' for problem in guard.member(name, data)]
    if installer:
        violations += [f'{INSTALLER_NAME}: {problem}' for problem in guard.installer(dist / INSTALLER_NAME, dist / SUMS_NAME)]
    for name in (KERNEL, RECORD):
        if name not in held['kernel']:
            violations.append(f'{ARCHIVE_NAMES["kernel"]}: missing {name}')
        elif name == KERNEL:
            _verify_clean_kernel_macho(name, held['kernel'][name], violations)
    _verify_kexts(ARCHIVE_NAMES['kexts'], held['kexts'], violations)
    plugin = _module('plugin_name', 'tooling/k27/plugin-name.py')
    abi = plugin.definition(REPO / 'package/PianoA830/adreno830/NativeAdrenoABI.h')[0]
    _verify_userland(ARCHIVE_NAMES['userland'], held['userland'], held['setup'], abi, violations)
    with tempfile.TemporaryDirectory(prefix='.verify-setup-') as tmp:
        for name, data in held['setup'].items():
            path = Path(tmp) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        files = _module('release_files', 'tooling/installer/release_files.py')
        violations += [f'{ARCHIVE_NAMES["setup"]}: {problem}' for problem in files.problems(Path(tmp) / 'setup')]
    if violations:
        raise ValueError('Prebuilt compliance gate failed:\n  - ' + '\n  - '.join(violations))
    return manifest


def unpack(dist, output, roles=tuple(ARCHIVE_NAMES)):
    """Unpack the archives of ROLES in DIST, which the caller has checked, into OUTPUT."""
    output = Path(output)
    for role in roles:
        shutil.rmtree(output / FOLDERS[role], ignore_errors=True)
    with tempfile.TemporaryDirectory(dir=output, prefix='.unpack-') as tmp:
        for role in roles:
            tar_path = Path(tmp) / f'{role}.tar'
            _zstd('-d', '-f', Path(dist) / ARCHIVE_NAMES[role], '-o', tar_path)
            _safe_extract_tar(tar_path, output)
            tar_path.unlink()
