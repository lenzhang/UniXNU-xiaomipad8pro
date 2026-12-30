#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Pack and compliance-check OS-specific all-in-one host installer .zip bundles (W-392):

  UniXNU-piano-<version>-windows.zip   install.cmd + installer.img + cache/ (+ optional platform-tools/)
  UniXNU-piano-<version>-macos.zip     install.sh  + installer.img + cache/ (+ optional platform-tools/)
  UniXNU-piano-<version>-linux.zip     install.sh  + installer.img + 70-unixnu-piano-installer.rules + cache/

Each bundle's cache/ pre-packages 100% of GitHub-hosted installation dependencies:
  - PREBUILT-SHA256SUMS, prebuilt-manifest.json
  - piano-prebuilt-{kernel,kexts,setup,userland}.tar.zst
  - active standalone enhancement packs from feeds.toml + manifests (unless --no-enhancement-packs)
  - cache/uefi/<sha256> pinned remote UEFI modules from setup/uefi.recipe.json (unless --no-uefi-cache)
  - cache/CACHE-SHA256SUMS over all files in cache/

Every generated .zip passes guard.py compliance scanning so zero Apple payloads, zero Android vendor
firmware blobs, and zero personal/host identity values ever enter a bundle.
"""
import argparse
import gzip
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import urllib.request
import zipfile

REPO = Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(REPO / 'tooling/installer'),
    str(REPO / 'tooling/build/support'),
    str(REPO / 'tooling/firmware'),
    str(REPO / 'tooling/update'),
]
import assembly  # noqa: E402
import guard  # noqa: E402
import package as update_package  # noqa: E402
import prebuilt  # noqa: E402
import release_files  # noqa: E402
import uefi_recipe  # noqa: E402

HOST_INSTALL_DIR = REPO / 'tooling/release/host-install'
UDEV_RULES_PATH = REPO / 'tooling/installer/70-unixnu-piano-installer.rules'
FETCH_PACKS = REPO / 'tooling/build/fetch-enhancement-packs.py'
FEEDS_PATH = REPO / 'feeds.toml'
OS_TARGETS = ('windows', 'macos', 'linux')
ZIP_DATE_TIME = (2026, 1, 1, 0, 0, 0)
BUNDLE_SUMS_NAME = 'HOST-BUNDLES-SHA256SUMS'
WINDOWS_PT_FILES = ('fastboot.exe', 'AdbWinApi.dll', 'AdbWinUsbApi.dll', 'libwinpthread-1.dll', 'NOTICE.txt')
POSIX_PT_FILES = ('fastboot', 'NOTICE.txt')


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def bundle_stem(version, os_name):
    clean = version.strip().removeprefix('v').removeprefix('V')
    return f'UniXNU-piano-{clean}-{os_name}'


def bundle_filename(version, os_name):
    return f'{bundle_stem(version, os_name)}.zip'


def remote_uefi_recipe(dist):
    """Extract setup/uefi.recipe.json from DIST/piano-prebuilt-setup.tar.zst and return
    (recipe_or_None, {sha256: (url, size, source_name, rel_path)} for non-tablet remote entries)."""
    members = prebuilt.read_archive(Path(dist) / prebuilt.ARCHIVE_NAMES['setup'])
    if f'setup/{release_files.UEFI}' in members or f'setup/{release_files.RECIPE[0]}' not in members:
        return None, {}
    recipe = json.loads(members[f'setup/{release_files.RECIPE[0]}'].decode('utf-8'))
    remote = {}
    for row in recipe.get('files', ()):
        src_name = row['source']
        base_url = recipe['sources'][src_name]
        if base_url.startswith('tablet://stock'):
            continue
        url = f"{base_url}/{row['path']}"
        remote.setdefault(row['sha256'], (url, int(row['bytes']), src_name, row['path']))
    return recipe, remote


def resolve_uefi_blobs(remote_map, uefi_sources=None, uefi_cache=None, allow_network=True):
    """Return {sha256: bytes} for every entry in REMOTE_MAP, verified by exact length and SHA-256."""
    resolved = {}
    for digest_hex, (url, size, src_name, rel_path) in sorted(remote_map.items()):
        data = None
        if uefi_sources is not None:
            cand = Path(uefi_sources) / src_name / rel_path
            if cand.is_file():
                data = cand.read_bytes()
        if data is None and uefi_cache is not None:
            cand = Path(uefi_cache) / digest_hex
            if cand.is_file():
                data = cand.read_bytes()
        if data is None:
            if not allow_network:
                raise ValueError(f'missing UEFI module {rel_path} ({digest_hex}) in --uefi-sources / --uefi-cache')
            req = urllib.request.Request(url, headers={'User-Agent': 'pack-host-bundles/1.2'})
            with urllib.request.urlopen(req, timeout=45) as resp:
                data = resp.read()
        if len(data) != size or sha256_bytes(data) != digest_hex:
            raise ValueError(f'UEFI module {rel_path} failed verification (got {len(data)} B, sha256 {sha256_bytes(data)}, '
                             f'expected {size} B, {digest_hex})')
        resolved[digest_hex] = data
    return resolved


def active_pack_names(feeds_path=None):
    """Active enhancement pack names declared in feeds.toml (e.g. ('directmetal',))."""
    path = Path(feeds_path) if feeds_path is not None else FEEDS_PATH
    data = tomllib.loads(path.read_text(encoding='utf-8'))
    return tuple(row['name'] for row in data.get('pack', ()) if row.get('name') in update_package.PACK_ABI)


def resolve_enhancement_packs(dist, packs_dir=None, feeds_path=None):
    """Locate or fetch verified active enhancement packs from feeds.toml (.manifest.json + .tar.gz): returns {filename: bytes}."""
    pack_names = active_pack_names(feeds_path)
    if not pack_names:
        return {}
    search_dirs = [Path(p) for p in (packs_dir, dist) if p is not None and Path(p).is_dir()]
    found = {}
    for name in pack_names:
        for folder in search_dirs:
            meta_path = folder / f'{name}.manifest.json'
            if not meta_path.is_file():
                continue
            meta_raw = meta_path.read_bytes()
            meta = json.loads(meta_raw.decode('utf-8'))
            arc_name = update_package.check_pack(meta, name)
            arc_path = folder / arc_name
            if arc_path.is_file() and sha256_file(arc_path) == meta['pack_sha256']:
                found[meta_path.name] = meta_raw
                found[arc_name] = arc_path.read_bytes()
                break
    if len(found) == 2 * len(pack_names):
        return found

    with tempfile.TemporaryDirectory(prefix='.host-bundle-packs-') as tmp:
        out_dir = Path(tmp) / 'dist'
        subprocess.run([sys.executable, '-B', str(FETCH_PACKS), '--dist', str(out_dir)], check=True, stdout=subprocess.DEVNULL)
        result = {}
        for name in pack_names:
            meta_path = out_dir / f'{name}.manifest.json'
            meta_raw = meta_path.read_bytes()
            meta = json.loads(meta_raw.decode('utf-8'))
            arc_name = update_package.check_pack(meta, name)
            arc_path = out_dir / arc_name
            if sha256_file(arc_path) != meta['pack_sha256']:
                raise ValueError(f'{arc_name}: SHA-256 mismatch after fetch-enhancement-packs')
            result[meta_path.name] = meta_raw
            result[arc_name] = arc_path.read_bytes()
        return result


def collect_platform_tools(os_name, directory):
    """Collect optional official fastboot binary (+ Windows companion DLLs) from DIRECTORY as [(rel, bytes, mode)]."""
    if directory is None:
        return []
    directory = Path(directory)
    if (directory / 'platform-tools').is_dir():
        directory = directory / 'platform-tools'
    required = 'fastboot.exe' if os_name == 'windows' else 'fastboot'
    if not (directory / required).is_file():
        raise ValueError(f'--platform-tools-{os_name}: {directory / required} not found')
    allowed = WINDOWS_PT_FILES if os_name == 'windows' else POSIX_PT_FILES
    items = []
    for name in allowed:
        path = directory / name
        if path.is_file():
            if path.is_symlink():
                raise ValueError(f'--platform-tools-{os_name}: refusing symlink {path}')
            mode = 0o755 if name in ('fastboot', 'fastboot.exe') else 0o644
            items.append((f'platform-tools/{name}', path.read_bytes(), mode))
    return items


def _write_deterministic_zip(zip_path, prefix, entries):
    """Write ENTRIES [(rel_path, bytes_or_Path, unix_mode)] under PREFIX/ into ZIP_PATH deterministically."""
    zip_path = Path(zip_path)
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_zip = zip_path.with_name(f'.{zip_path.name}.tmp')
    seen = set()
    try:
        with zipfile.ZipFile(tmp_zip, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            for rel, payload, mode in sorted(entries, key=lambda row: row[0]):
                norm = PurePosixPath(rel).as_posix()
                if norm.startswith('/') or '..' in PurePosixPath(norm).parts or not norm:
                    raise ValueError(f'unsafe zip member path: {rel}')
                arcname = f'{prefix}/{norm}'
                if arcname in seen:
                    raise ValueError(f'duplicate zip member: {arcname}')
                seen.add(arcname)
                info = zipfile.ZipInfo(filename=arcname, date_time=ZIP_DATE_TIME)
                info.create_system = 3  # Unix permissions in high 16 bits of external_attr
                info.external_attr = ((0o100000 | (mode & 0o777)) & 0xFFFF) << 16
                already_compressed = norm.endswith(('.zst', '.gz', '.img'))
                compress_type = zipfile.ZIP_STORED if already_compressed else zipfile.ZIP_DEFLATED
                data = payload.read_bytes() if isinstance(payload, Path) else payload
                zf.writestr(info, data, compress_type=compress_type)
        tmp_zip.replace(zip_path)
    finally:
        tmp_zip.unlink(missing_ok=True)


def verify_host_bundle(zip_path, os_name, expected_version, allowed_uefi_digests=None):
    """Compliance & integrity gate for a packaged host .zip bundle:
    - Verifies zip structure, permissions, CRLF on install.cmd, executable bit on install.sh.
    - Verifies CACHE-SHA256SUMS and PREBUILT-SHA256SUMS over all cached release assets.
    - Runs guard.Guard() across every member (including nested .tar.gz packs and installer.img initramfs)
      so Apple payloads, Android vendor firmware blobs, and personal/host values are strictly rejected."""
    allowed_uefi_digests = dict(allowed_uefi_digests or {})
    prefix = bundle_stem(expected_version, os_name)
    gate = guard.Guard()
    violations = []

    with zipfile.ZipFile(zip_path, 'r') as zf:
        infos = zf.infolist()
        if not infos:
            raise ValueError(f'{zip_path.name}: empty zip archive')
        by_rel = {}
        modes = {}
        for info in infos:
            name = info.filename
            if '\\' in name or name.startswith('/') or '..' in PurePosixPath(name).parts:
                violations.append(f'unsafe path in zip: {name!r}')
                continue
            if not name.startswith(prefix + '/'):
                violations.append(f'entry outside {prefix}/: {name!r}')
                continue
            unix_type = (info.external_attr >> 16) & 0o170000
            if unix_type == 0o120000:
                violations.append(f'forbidden symlink in zip: {name!r}')
                continue
            if info.is_dir():
                continue
            rel = name[len(prefix) + 1:]
            if rel in by_rel:
                violations.append(f'duplicate entry in zip: {rel!r}')
                continue
            by_rel[rel] = zf.read(info)
            modes[rel] = (info.external_attr >> 16) & 0o777

    if violations:
        raise ValueError(f'{Path(zip_path).name} failed structure gate:\n  - ' + '\n  - '.join(violations))

    # Required OS launcher & permissions.
    if os_name == 'windows':
        if 'install.cmd' not in by_rel:
            violations.append('missing install.cmd')
        else:
            raw_cmd = by_rel['install.cmd']
            if b'\r\n' not in raw_cmd or b'\n' in raw_cmd.replace(b'\r\n', b''):
                violations.append('install.cmd must use CRLF line endings')
        if 'install.sh' in by_rel:
            violations.append('windows bundle should not carry install.sh')
    else:
        if 'install.sh' not in by_rel:
            violations.append('missing install.sh')
        elif not (modes['install.sh'] & 0o111):
            violations.append(f'install.sh is not executable (mode {modes["install.sh"]:#o})')
        if os_name == 'linux' and '70-unixnu-piano-installer.rules' not in by_rel:
            violations.append('linux bundle missing 70-unixnu-piano-installer.rules')
        if 'platform-tools/fastboot' in modes and not (modes['platform-tools/fastboot'] & 0o111):
            violations.append('platform-tools/fastboot is not executable')

    for req in ('installer.img', 'PREBUILT-SHA256SUMS', 'cache/PREBUILT-SHA256SUMS',
                'cache/prebuilt-manifest.json', 'cache/CACHE-SHA256SUMS',
                *(f'cache/{a}' for a in prebuilt.ARCHIVE_NAMES.values())):
        if req not in by_rel:
            violations.append(f'missing required file {req}')

    if violations:
        raise ValueError(f'{Path(zip_path).name} failed completeness gate:\n  - ' + '\n  - '.join(violations))

    if by_rel['PREBUILT-SHA256SUMS'] != by_rel['cache/PREBUILT-SHA256SUMS']:
        violations.append('top-level PREBUILT-SHA256SUMS differs from cache/PREBUILT-SHA256SUMS')

    prebuilt_sums = {}
    for line in by_rel['PREBUILT-SHA256SUMS'].decode('utf-8').splitlines():
        m = re.fullmatch(r'([0-9a-f]{64})  (\S+)', line)
        if not m:
            violations.append(f'malformed PREBUILT-SHA256SUMS line: {line!r}')
        else:
            prebuilt_sums[m.group(2)] = m.group(1)

    if sha256_bytes(by_rel['installer.img']) != prebuilt_sums.get('installer.img'):
        violations.append('installer.img SHA-256 mismatch against PREBUILT-SHA256SUMS')
    for name in (prebuilt.MANIFEST_NAME, *prebuilt.ARCHIVE_NAMES.values()):
        if sha256_bytes(by_rel[f'cache/{name}']) != prebuilt_sums.get(name):
            violations.append(f'cache/{name} SHA-256 mismatch against PREBUILT-SHA256SUMS')

    cache_sums = {}
    for line in by_rel['cache/CACHE-SHA256SUMS'].decode('utf-8').splitlines():
        m = re.fullmatch(r'([0-9a-f]{64})  (\S+)', line)
        if not m:
            violations.append(f'malformed CACHE-SHA256SUMS line: {line!r}')
        else:
            cache_sums[m.group(2)] = m.group(1)

    actual_cache_files = {rel[len('cache/'):]: data for rel, data in by_rel.items()
                          if rel.startswith('cache/') and rel != 'cache/CACHE-SHA256SUMS'}
    if set(cache_sums) != set(actual_cache_files):
        violations.append(f'CACHE-SHA256SUMS file set mismatch: listed {sorted(cache_sums)}, '
                          f'actual {sorted(actual_cache_files)}')
    for rel_cache, data in sorted(actual_cache_files.items()):
        if cache_sums.get(rel_cache) != sha256_bytes(data):
            violations.append(f'CACHE-SHA256SUMS digest mismatch for cache/{rel_cache}')

    # Compliance scan every file in the zip via guard.Guard().
    with tempfile.TemporaryDirectory(prefix='.verify-bundle-') as tmp:
        tmp_dir = Path(tmp)
        inst_path = tmp_dir / 'installer.img'
        sums_path = tmp_dir / 'PREBUILT-SHA256SUMS'
        inst_path.write_bytes(by_rel['installer.img'])
        sums_path.write_bytes(by_rel['PREBUILT-SHA256SUMS'])
        violations.extend(f'installer.img: {p}' for p in gate.installer(inst_path, sums_path))

        for role, arc_name in prebuilt.ARCHIVE_NAMES.items():
            arc_path = tmp_dir / arc_name
            arc_path.write_bytes(by_rel[f'cache/{arc_name}'])
            members = prebuilt.read_archive(arc_path, violations)
            for m_name, m_data in members.items():
                violations.extend(f'cache/{arc_name}: {p}' for p in gate.member(m_name, m_data))

    for rel, data in sorted(by_rel.items()):
        if rel == 'installer.img' or rel in {f'cache/{a}' for a in prebuilt.ARCHIVE_NAMES.values()}:
            continue
        if rel.startswith('cache/uefi/'):
            sha_name = rel[len('cache/uefi/'):]
            expected_size = allowed_uefi_digests.get(sha_name)
            if expected_size is None:
                violations.append(f'{rel}: unpinned UEFI file not in setup/uefi.recipe.json')
                continue
            if len(data) != expected_size or sha256_bytes(data) != sha_name:
                violations.append(f'{rel}: UEFI module digest or size mismatch')
            for rule in gate.rules(rel, data):
                if rule != 'holds UEFI drivers of the vendor or Microsoft':
                    violations.append(f'{rel}: {rule}')
            continue
        violations.extend(gate.member(rel, data))
        if rel.endswith('.tar.gz'):
            with gzip.GzipFile(fileobj=io.BytesIO(data), mode='rb') as gz:
                tar_bytes = gz.read()
            violations.extend(gate.member(rel[:-3], tar_bytes))

    if violations:
        raise ValueError(f'{Path(zip_path).name} failed compliance gate:\n  - ' + '\n  - '.join(violations))


def build_host_bundles(dist, output_dir=None, version=None, targets=OS_TARGETS,
                       uefi_sources=None, uefi_cache=None, include_uefi=True,
                       packs_dir=None, include_packs=True, platform_tools=None, allow_network=True):
    """Build and verify OS-specific .zip bundles from a verified maintenance release DIST."""
    dist = Path(dist).resolve()
    output_dir = Path(output_dir).resolve() if output_dir else dist
    manifest = prebuilt.verify_clean_prebuilt(dist, installer=True)
    ver = (version or manifest['version']).strip().removeprefix('v').removeprefix('V')
    platform_tools = dict(platform_tools or {})

    _, remote_uefi = remote_uefi_recipe(dist)
    uefi_blobs = resolve_uefi_blobs(remote_uefi, uefi_sources=uefi_sources,
                                    uefi_cache=uefi_cache, allow_network=allow_network) if (include_uefi and remote_uefi) else {}
    allowed_uefi_sizes = {sha: info[1] for sha, info in remote_uefi.items()} if include_uefi else {}

    pack_blobs = resolve_enhancement_packs(dist, packs_dir=packs_dir) if include_packs else {}

    shared_cache = {}
    for name in (prebuilt.SUMS_NAME, prebuilt.MANIFEST_NAME, *prebuilt.ARCHIVE_NAMES.values()):
        shared_cache[name] = (dist / name).read_bytes()
    for name, data in sorted(pack_blobs.items()):
        shared_cache[name] = data
    for sha_hex, data in sorted(uefi_blobs.items()):
        shared_cache[f'uefi/{sha_hex}'] = data

    cache_sums_text = ''.join(f'{sha256_bytes(data)}  {rel}\n' for rel, data in sorted(shared_cache.items()))

    built_paths = []
    for os_name in targets:
        if os_name not in OS_TARGETS:
            raise ValueError(f'unsupported OS target: {os_name}')
        prefix = bundle_stem(ver, os_name)
        entries = [
            ('installer.img', dist / 'installer.img', 0o644),
            ('PREBUILT-SHA256SUMS', shared_cache[prebuilt.SUMS_NAME], 0o644),
            ('cache/CACHE-SHA256SUMS', cache_sums_text.encode('utf-8'), 0o644),
        ]
        for rel, data in sorted(shared_cache.items()):
            entries.append((f'cache/{rel}', data, 0o644))

        if os_name == 'windows':
            entries.append(('install.cmd', (HOST_INSTALL_DIR / 'install.cmd').read_bytes(), 0o644))
        elif os_name == 'macos':
            entries.append(('install.sh', (HOST_INSTALL_DIR / 'install.sh').read_bytes(), 0o755))
        elif os_name == 'linux':
            entries.append(('install.sh', (HOST_INSTALL_DIR / 'install.sh').read_bytes(), 0o755))
            entries.append(('70-unixnu-piano-installer.rules', UDEV_RULES_PATH.read_bytes(), 0o644))

        entries.extend(collect_platform_tools(os_name, platform_tools.get(os_name)))

        zip_path = output_dir / bundle_filename(ver, os_name)
        _write_deterministic_zip(zip_path, prefix, entries)
        verify_host_bundle(zip_path, os_name, ver, allowed_uefi_digests=allowed_uefi_sizes)
        built_paths.append(zip_path)

    sums_lines = ''.join(f'{sha256_file(p)}  {p.name}\n' for p in built_paths)
    (output_dir / BUNDLE_SUMS_NAME).write_text(sums_lines, encoding='utf-8')
    return built_paths


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--dist', type=Path, required=True, help='verified maintenance release directory')
    p.add_argument('--output', type=Path, help='output directory for .zip bundles (default: --dist)')
    p.add_argument('--version', help='override version string (default: prebuilt-manifest.json version)')
    p.add_argument('--os', dest='targets', choices=OS_TARGETS, action='append', help='target OS (repeatable; default all 3)')
    p.add_argument('--uefi-sources', type=Path, help='directory of piano-uefi / Device-Binaries / Mu-Silicium checkouts')
    p.add_argument('--uefi-cache', type=Path, help='directory of pre-fetched <sha256> UEFI modules')
    p.add_argument('--no-uefi-cache', action='store_true', help='do not include cache/uefi/<sha256> in bundles')
    p.add_argument('--packs-dir', type=Path, help='directory holding verified directmetal/directinfer packs')
    p.add_argument('--no-enhancement-packs', action='store_true', help='do not include directmetal/directinfer packs')
    p.add_argument('--no-network', action='store_true', help='require all UEFI modules & packs locally')
    for os_name in OS_TARGETS:
        p.add_argument(f'--platform-tools-{os_name}', type=Path,
                       help=f'optional official platform-tools folder to bundle for {os_name}')
    args = p.parse_args(argv)
    pt = {os_name: getattr(args, f'platform_tools_{os_name}') for os_name in OS_TARGETS}
    built = build_host_bundles(
        dist=args.dist,
        output_dir=args.output,
        version=args.version,
        targets=tuple(args.targets or OS_TARGETS),
        uefi_sources=args.uefi_sources,
        uefi_cache=args.uefi_cache,
        include_uefi=not args.no_uefi_cache,
        packs_dir=args.packs_dir,
        include_packs=not args.no_enhancement_packs,
        platform_tools=pt,
        allow_network=not args.no_network,
    )
    for path in built:
        print(f'{sha256_file(path)}  {path}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, zipfile.BadZipFile, tarfile.TarError, subprocess.CalledProcessError) as err:
        sys.exit(f'pack-host-bundles.py: {err}')
