#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Pre-reboot macOS staging for zero-Wi-Fi Maintenance Linux OS updates (W-392).

Runs inside running macOS (Python 3.9+ stdlib only) using macOS's active Wi-Fi and system proxy:
  1. Resolves the target release from GitHub Releases (or --from DIR|URL / --version TAG).
  2. Downloads and SHA-256-verifies PREBUILT-SHA256SUMS, prebuilt-manifest.json, installer.img,
     all 4 piano-prebuilt-*.tar.zst archives, all pinned remote UEFI recipe modules, and Apple's
     KernelCache + TrustCaches (plus full Apple AEA payloads + WKMS FCS keys when --apple is set)
     into /Volumes/Shared/piano-cache/.
  3. Unpacks and segment-verifies installer.img directly into ESP EFI/UniXNU/Installer/<ver>-<sha8>/
     and atomically updates EFI/UniXNU/unixnu.toml's maint-linux entry, eliminating the extra
     self-update reboot and allowing Maintenance Linux to complete the upgrade 100% offline.
"""
import argparse
from contextlib import contextmanager
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import json
import lzma
import os
from pathlib import Path, PurePosixPath
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from xml.parsers.expat import ExpatError
import zlib

try:
    import tomllib
except ModuleNotFoundError:
    tomllib = None

RELEASES_API = 'https://api.github.com/repos/lenzhang/UniXNU-xiaomipad8pro/releases'
DEFAULT_RELEASE_BASE = 'https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download'
RAW_MAIN_VERSION = 'https://raw.githubusercontent.com/lenzhang/UniXNU-xiaomipad8pro/main/VERSION'
GITHUB_PREFIXES = ('https://github.com/', 'https://raw.githubusercontent.com/')
GITHUB_MIRRORS = ('https://ghfast.top', 'https://gh-proxy.com', 'https://ghproxy.net')
COMMIT_MIRRORS = ('https://fastly.jsdelivr.net', 'https://gcore.jsdelivr.net', 'https://cdn.jsdelivr.net')   # as in the installer's transfer.py
PROXY_ENVS = ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY')
GIB = 1 << 30
STOCK_SHARED_MAX_BYTES = 8 * GIB
SYSTEM_SHARED_ENTRIES = frozenset({
    'piano-update', 'piano-rc-stage', 'piano-cache', '.Spotlight-V100', '.fseventsd', '.Trashes',
    '.TemporaryItems', '.DocumentRevisions-V100', '.PKInstallSandboxManager-SystemSoftware',
    '.HFS+ Private Directory Data\r', '.journal', '.journal_info_block', '.DS_Store', '.kind',
})
ARCHIVE_NAMES = (
    'piano-prebuilt-kernel.tar.zst',
    'piano-prebuilt-kexts.tar.zst',
    'piano-prebuilt-setup.tar.zst',
    'piano-prebuilt-userland.tar.zst',
)
UPDATE_APPLE_COMPONENTS = ('KernelCache', 'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache')
FULL_APPLE_COMPONENTS = ('OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS',
                         'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache', 'KernelCache')
INSTALLER_DIR = 'EFI/UniXNU/Installer'
INSTALLER_KEEP = (INSTALLER_DIR + '/backup', INSTALLER_DIR + '/work')
AUTO_UPDATE_REL = INSTALLER_DIR + '/work/auto-update.json'
ESP_CACHE_REL = 'EFI/UniXNU/Cache'
ESP_UPDATES_REL = 'EFI/UniXNU/Update'
MENU_REL = 'EFI/UniXNU/unixnu.toml'
INSTALLER_ID = 'maint-linux'
ENV_NAMES = ('Image', 'initramfs.img', 'piano.dtb', 'cmdline')
ENTRY_KEYS = (('path', 'Image'), ('initrd', 'initramfs.img'), ('dtb', 'piano.dtb'))
PAGE = 4096
READ_CHUNK = 256 << 10
RANGE_CHUNK = 32 << 20
MIN_BATTERY = 30
RETRIES = 6

# Tracks active raw-FAT32 staged mount directories opened via open_hidden_esp() on macOS 27.3.1 (26C91)
# where msdosfs.kext is absent from the base KernelCache:
#   {mnt.resolve(): {'free_bytes': int, 'cluster_bytes': int, 'initial_cluster_bytes': int, 'raw_dev': str}}
_RAW_ESP_MOUNTS = {}


def _tree_cluster_bytes(root, cluster_bytes):
    root = Path(root)
    if not root.is_dir():
        return 0
    cb = max(int(cluster_bytes or PAGE), 512)
    total = 0
    for p in root.rglob('*'):
        if p.is_file() and not p.is_symlink():
            sz = p.stat().st_size
            if sz > 0:
                total += -(-sz // cb) * cb
    return total


def esp_free_bytes_for(path, explicit_free_bytes=None):
    """Return effective remaining free bytes when PATH resides inside a raw-FAT32 staged ESP directory
    (or EXPLICIT_FREE_BYTES if given); return None for regular VFS mounts/directories."""
    if explicit_free_bytes is not None:
        return int(explicit_free_bytes)
    if not _RAW_ESP_MOUNTS:
        return None
    resolved = Path(path).resolve()
    for mnt_root, meta in list(_RAW_ESP_MOUNTS.items()):
        if resolved == mnt_root or resolved.is_relative_to(mnt_root):
            used = _tree_cluster_bytes(mnt_root, meta['cluster_bytes'])
            esp_avail = max(0, meta['free_bytes'] + meta['initial_cluster_bytes'] - used)
            host_avail = shutil.disk_usage(mnt_root if mnt_root.exists() else mnt_root.parent).free
            return min(esp_avail, host_avail)
    return None


class StageError(RuntimeError):
    pass


def log(msg):
    print(f'piano-update: {msg}', flush=True)


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as stream:
        while True:
            chunk = stream.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def parse_sha256sums(text):
    out = {}
    for line in text.splitlines():
        m = re.fullmatch(r'([0-9a-fA-F]{64}) [ *](\S+)', line.strip())
        if m:
            out[m.group(2)] = m.group(1).lower()
    return out


def parse_version(text):
    s = (text or '').strip()
    m = re.fullmatch(r'[vV]?(\d+)\.(\d+)\.(\d+)(?:-(dp(\d+)|rc(?:\.?(\d+))?))?', s)
    if not m:
        return None
    major, minor, patch, suffix, dp, rc = m.groups()
    core = (int(major), int(minor), int(patch))
    if suffix is None:
        return (*core, 3, 0)
    if dp is not None:
        n = int(dp)
        return None if n > 0xFFFF else (*core, 1, n)
    n = int(rc) if rc is not None else 0
    return None if n > 0xFFFF else (*core, 2, n)


def macos_system_proxies():
    """Discover active HTTP/HTTPS proxies from macOS SystemConfiguration (`scutil --proxy`) when sudo/launchd
    stripped environment proxy variables."""
    if any(os.environ.get(k, '').strip() for k in PROXY_ENVS):
        return {k.lower().replace('_proxy', ''): os.environ[k].strip()
                for k in PROXY_ENVS if os.environ.get(k, '').strip()}
    scutil = Path('/usr/sbin/scutil')
    if not scutil.is_file():
        return {}
    try:
        out = subprocess.check_output([str(scutil), '--proxy'], text=True, stderr=subprocess.DEVNULL, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return {}
    kv = {}
    for line in out.splitlines():
        m = re.match(r'^\s*([A-Za-z0-9]+)\s*:\s*(.+?)\s*$', line)
        if m:
            kv[m.group(1)] = m.group(2)
    proxies = {}
    if kv.get('HTTPEnable') == '1' and kv.get('HTTPProxy') and kv.get('HTTPPort'):
        proxies['http'] = f"http://{kv['HTTPProxy']}:{kv['HTTPPort']}"
    if kv.get('HTTPSEnable') == '1' and kv.get('HTTPSProxy') and kv.get('HTTPSPort'):
        proxies['https'] = f"http://{kv['HTTPSProxy']}:{kv['HTTPSPort']}"
    elif 'http' in proxies:
        proxies['https'] = proxies['http']
    return proxies


def build_opener(proxies=None, apple_only=False):
    handlers = []
    if proxies is not None:
        handlers.append(urllib.request.ProxyHandler(proxies))
    if apple_only:
        handlers.append(_AppleRedirect())
    return urllib.request.build_opener(*handlers)


def official_apple_url(url):
    parsed = urllib.parse.urlsplit(url)
    host = parsed.hostname or ''
    if (parsed.scheme != 'https' or parsed.username or parsed.password
            or parsed.port not in (None, 443)
            or not (host in ('apple.com', 'cdn-apple.com') or host.endswith('.apple.com')
                    or host.endswith('.cdn-apple.com'))):
        raise StageError(f'refusing non-Apple URL: {url}')
    return url


class _AppleRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        official_apple_url(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def open_apple(req, proxies=None, timeout=60):
    """Try direct domestic Apple CDN first when a proxy is configured; fall back to proxy if direct route fails."""
    if proxies:
        try:
            return build_opener(proxies={}, apple_only=True).open(req, timeout=min(timeout, 12))
        except OSError:
            pass
    return build_opener(proxies=proxies, apple_only=True).open(req, timeout=timeout)


DIRECT_TIMEOUT = 5   # seconds for GitHub itself when there are mirrors behind it and no proxy in front
# The mirror that answered with the right bytes after GitHub itself had failed: {(GitHub prefix, the proxies): mirror}. Later files
# ask it first, so an unreachable GitHub costs one timeout and not one per file (the installer's transfer.py does the same).
_GOOD_MIRROR = {}
_GOOD_MIRROR_LOCK = threading.Lock()


def _mirror_key(url, proxies):
    prefix = next((p for p in GITHUB_PREFIXES if str(url).startswith(p)), None)
    return prefix, tuple(sorted((proxies or {}).items()))


def _note_route(url, proxies, mirror):
    """MIRROR served URL, checked; None: GitHub itself did, or the remembered mirror failed."""
    with _GOOD_MIRROR_LOCK:
        if mirror:
            _GOOD_MIRROR[_mirror_key(url, proxies)] = mirror
        else:
            _GOOD_MIRROR.pop(_mirror_key(url, proxies), None)


def _mirrored(url):
    """{mirror: its address of URL}, in the order they are asked; jsDelivr only for a file at a commit (a branch may be days old there)."""
    addresses = {p.rstrip('/'): f'{p.rstrip("/")}/{url}' for p in GITHUB_MIRRORS}
    pinned = re.fullmatch(r'https://raw[.]githubusercontent[.]com/([^/]+/[^/]+)/([0-9a-f]{40})/([^?]+)', url)
    if pinned:
        addresses.update({p: f'{p}/gh/{pinned[1]}@{pinned[2]}/{pinned[3]}' for p in COMMIT_MIRRORS})
    return addresses


def mirror_urls(url, allow_mirrors=False, proxies=None):
    """The addresses to ask for URL, in order: GitHub, then the mirrors; with a mirror known to work, that one first and GitHub last."""
    text = str(url)
    if not allow_mirrors or not text.startswith(GITHUB_PREFIXES):
        return [text]
    mirrors = _mirrored(text)
    with _GOOD_MIRROR_LOCK:
        good = _GOOD_MIRROR.get(_mirror_key(text, proxies))
    if good in mirrors:
        return [mirrors.pop(good), *mirrors.values(), text]
    return [text, *mirrors.values()]


def fetch_bytes(url, proxies=None, timeout=30, allow_mirrors=False, headers=None):
    hdrs = {'User-Agent': 'piano-update-stage/1.2'}
    if headers:
        hdrs.update(headers)
    candidates = mirror_urls(url, allow_mirrors=allow_mirrors)
    last_err = None
    for idx, candidate in enumerate(candidates):
        use_proxies = {} if (idx > 0 and proxies) else proxies
        opener = build_opener(proxies=use_proxies)
        fast_direct = idx == 0 and len(candidates) > 1 and not proxies
        tries = 1 if fast_direct else 2
        eff_timeout = min(timeout, 5) if fast_direct else timeout
        for attempt in range(1, tries + 1):
            try:
                req = urllib.request.Request(candidate, headers=hdrs)
                with opener.open(req, timeout=eff_timeout) as resp:
                    return resp.read()
            except (OSError, http.client.HTTPException) as err:
                last_err = err
                if isinstance(err, urllib.error.HTTPError) and err.code == 404 and idx == 0:
                    raise StageError(f'{url}: HTTP 404') from err
                if attempt < tries:
                    time.sleep(1)
    raise StageError(f'failed to download {url}: {last_err}')


def download_verified(url, dest, expected_sha256, expected_size=None, proxies=None, extra_check=None):
    """Download URL (or copy local Path) to DEST, verifying SHA-256 (and EXTRA_CHECK) before atomic rename."""
    dest = Path(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file():
        if (expected_size is None or dest.stat().st_size == expected_size) and sha256_file(dest) == expected_sha256:
            if extra_check is None:
                return dest
            try:
                extra_check(dest)
                return dest
            except Exception:
                dest.unlink(missing_ok=True)
        else:
            dest.unlink(missing_ok=True)

    part = dest.with_name(dest.name + '.part')
    if not re.match(r'^https?://', str(url)):
        src = Path(url)
        if not src.is_file():
            raise StageError(f'missing source file: {src}')
        shutil.copyfile(src, part)
        actual = sha256_file(part)
        if actual != expected_sha256:
            part.unlink(missing_ok=True)
            raise StageError(f'{dest.name}: SHA-256 {actual}, expected {expected_sha256}')
        if extra_check is not None:
            extra_check(part)
        os.replace(part, dest)
        return dest

    candidates = mirror_urls(url, allow_mirrors=bool(expected_sha256), proxies=proxies)
    last_err = None
    direct_failed = False
    for idx, candidate in enumerate(candidates):
        direct = candidate == str(url)
        mirror = next((m for m, address in _mirrored(str(url)).items() if address == candidate), None)
        use_proxies = {} if (not direct and proxies) else proxies
        opener = build_opener(proxies=use_proxies)
        fast_direct = direct and idx == 0 and len(candidates) > 1 and not proxies
        tries = 1 if fast_direct else 3
        eff_timeout = DIRECT_TIMEOUT if fast_direct else 45
        for attempt in range(1, tries + 1):
            try:
                resume_at = part.stat().st_size if part.is_file() else 0
                hdrs = {'User-Agent': 'piano-update-stage/1.2'}
                if resume_at > 0:
                    hdrs['Range'] = f'bytes={resume_at}-'
                req = urllib.request.Request(candidate, headers=hdrs)
                with opener.open(req, timeout=eff_timeout) as resp:
                    mode = 'ab' if (resume_at > 0 and getattr(resp, 'status', 200) == 206) else 'wb'
                    with open(part, mode) as out:
                        while True:
                            block = resp.read(READ_CHUNK)
                            if not block:
                                break
                            out.write(block)
                        out.flush()
                        os.fsync(out.fileno())
                actual = sha256_file(part)
                if expected_size is not None and part.stat().st_size != expected_size:
                    part.unlink(missing_ok=True)
                    raise StageError(f'{dest.name}: size {part.stat().st_size}, expected {expected_size}')
                if actual != expected_sha256:
                    part.unlink(missing_ok=True)
                    raise StageError(f'{dest.name}: SHA-256 {actual}, expected {expected_sha256}')
                if extra_check is not None:
                    extra_check(part)
                os.replace(part, dest)
                if len(candidates) > 1 and (direct or direct_failed):
                    _note_route(url, proxies, mirror)
                return dest
            except (OSError, http.client.HTTPException, StageError) as err:
                last_err = err
                if isinstance(err, urllib.error.HTTPError) and err.code == 416:
                    part.unlink(missing_ok=True)
                    continue
                if isinstance(err, urllib.error.HTTPError) and err.code == 404 and direct:
                    raise StageError(f'{url}: HTTP 404') from err
                if isinstance(err, StageError):
                    part.unlink(missing_ok=True)
                    break
                if attempt < tries:
                    time.sleep(min(4, attempt))
        if direct:
            direct_failed = True
        elif idx == 0:
            _note_route(url, proxies, None)
    raise StageError(f'failed to download and verify {dest.name}: {last_err}')


# ---- installer.img segment & initramfs inspector ------------------------------------------------------------

def _cpio_files(data):
    files = {}
    at = 0
    while at + 110 <= len(data) and data[at:at + 6] == b'070701':
        fields = [int(data[at + 6 + 8 * i:at + 14 + 8 * i], 16) for i in range(13)]
        mode, filesize, namesize = fields[1], fields[6], fields[11]
        name = data[at + 110:at + 110 + namesize - 1].decode('utf-8', 'replace')
        start = (at + 110 + namesize + 3) & ~3
        if name == 'TRAILER!!!':
            break
        if (mode & 0o170000) == 0o100000:
            files[name] = data[start:start + filesize]
        at = (start + filesize + 3) & ~3
    return files


def inspect_installer_image(image_path):
    """Unpack and verify an Android v2 installer.img: returns dict with unpacked ESP files (Image, initramfs.img,
    piano.dtb, cmdline) and embedded release metadata (prebuilt_sums, pins, release)."""
    raw = Path(image_path).read_bytes()
    if len(raw) < PAGE or raw[:8] != b'ANDROID!' or struct.unpack_from('<I', raw, 40)[0] != 2:
        raise StageError('installer.img is not a valid Android v2 boot image')
    ksize = struct.unpack_from('<I', raw, 8)[0]
    rsize = struct.unpack_from('<I', raw, 16)[0]
    dsize = struct.unpack_from('<I', raw, 1648)[0]
    up = lambda n: -(-n // PAGE) * PAGE  # noqa: E731
    roff = PAGE + up(ksize)
    doff = roff + up(rsize)
    if doff + dsize > len(raw):
        raise StageError('installer.img segments exceed file size')
    kernel_gz = raw[PAGE:PAGE + ksize]
    ramdisk = raw[roff:roff + rsize]
    dtb = raw[doff:doff + dsize]
    cmdline = raw[64:576].split(b'\0', 1)[0]
    try:
        kernel = zlib.decompress(kernel_gz, wbits=31)
    except zlib.error as err:
        raise StageError(f'installer.img kernel is not valid gzip: {err}') from err
    for label, blob in (('Image', kernel), ('initramfs.img', ramdisk), ('piano.dtb', dtb)):
        if not blob:
            raise StageError(f'installer.img {label} segment is empty')
    cmdline_str = cmdline.decode('ascii', 'replace').strip()
    words = dict(w.split('=', 1) for w in cmdline_str.split() if '=' in w)
    initrd_sha = words.get('piano.initrd_sha256')
    actual_initrd_sha = sha256_bytes(ramdisk)
    if initrd_sha != actual_initrd_sha:
        raise StageError('installer.img cmdline piano.initrd_sha256 does not match initramfs.img')

    try:
        cpio_raw = lzma.decompress(ramdisk)
    except lzma.LZMAError as err:
        raise StageError(f'installer.img initramfs is not valid LZMA/XZ: {err}') from err
    embedded = _cpio_files(cpio_raw)

    meta_raw = embedded.get('etc/piano-installer.json')
    if meta_raw:
        meta = json.loads(meta_raw.decode('utf-8'))
        if meta.get('kernel_sha256') and meta['kernel_sha256'] != sha256_bytes(kernel):
            raise StageError('installer.img Image digest differs from /etc/piano-installer.json')
        if meta.get('dtb_sha256') and meta['dtb_sha256'] != sha256_bytes(dtb):
            raise StageError('installer.img piano.dtb digest differs from /etc/piano-installer.json')
    else:
        meta = {}

    prebuilt_sums = parse_sha256sums(embedded['opt/piano/prebuilt.sha256'].decode('utf-8')) \
        if 'opt/piano/prebuilt.sha256' in embedded else {}
    release_meta = json.loads(embedded['opt/piano/release.json'].decode('utf-8')) \
        if 'opt/piano/release.json' in embedded else {}
    pins_meta = json.loads(embedded['opt/piano/src/tooling/repro/pins.json'].decode('utf-8')) \
        if 'opt/piano/src/tooling/repro/pins.json' in embedded else None

    return {
        'env_files': {
            'Image': kernel,
            'initramfs.img': ramdisk,
            'piano.dtb': dtb,
            'cmdline': cmdline_str.encode('ascii') + b'\n',
        },
        'cmdline': cmdline_str,
        'initrd_sha256': actual_initrd_sha,
        'meta': meta,
        'prebuilt_sums': prebuilt_sums,
        'release': release_meta,
        'pins': pins_meta,
    }


# ---- setup archive UEFI recipe reader (works with zstd OR macOS/Windows bsdtar) -----------------------------

def read_setup_uefi_rows(setup_archive, manifest=None):
    """Return [(url, sha256, bytes)] of remote UEFI modules required by piano-prebuilt-setup.tar.zst."""
    if isinstance(manifest, dict) and isinstance(manifest.get('remote_uefi'), list):
        return [(row['url'], row['sha256'], int(row['bytes'])) for row in manifest['remote_uefi']]
    setup_archive = Path(setup_archive)
    recipe = None
    has_image = False
    try:
        from compression import zstd as _py_zstd
    except ImportError:
        _py_zstd = None
    if _py_zstd is not None:
        import io as _io
        with tarfile.open(fileobj=_io.BytesIO(_py_zstd.decompress(setup_archive.read_bytes())), mode='r:') as tar:
            for member in tar.getmembers():
                if not member.isfile():
                    continue
                if member.name == 'setup/uefi.img':
                    has_image = True
                elif member.name == 'setup/uefi.recipe.json':
                    recipe = json.loads(tar.extractfile(member).read().decode('utf-8'))
    else:
        zstd_bin = shutil.which('zstd', path=os.environ.get('PATH', os.defpath) + ':/usr/local/bin:/opt/homebrew/bin')
        if zstd_bin:
            proc = subprocess.Popen([zstd_bin, '-d', '-q', '-c', str(setup_archive)], stdout=subprocess.PIPE)
            try:
                with tarfile.open(fileobj=proc.stdout, mode='r|') as tar:
                    for member in tar:
                        if not member.isfile():
                            continue
                        if member.name == 'setup/uefi.img':
                            has_image = True
                        elif member.name == 'setup/uefi.recipe.json':
                            recipe = json.loads(tar.extractfile(member).read().decode('utf-8'))
            finally:
                proc.stdout.close()
                rc = proc.wait()
            if rc != 0:
                raise StageError(f'{setup_archive.name}: zstd exited with {rc}')
        else:
            tar_bin = '/usr/bin/tar' if Path('/usr/bin/tar').is_file() else (shutil.which('tar') or 'tar')
            listing = subprocess.check_output([tar_bin, '-tf', str(setup_archive)], text=True).splitlines()
            names = {line.strip() for line in listing}
            if 'setup/uefi.img' in names:
                has_image = True
            elif 'setup/uefi.recipe.json' in names:
                raw = subprocess.check_output([tar_bin, '-xOf', str(setup_archive), 'setup/uefi.recipe.json'])
                recipe = json.loads(raw.decode('utf-8'))
    if has_image or not recipe:
        return []
    rows = []
    for row in recipe.get('files', ()):
        url = f"{recipe['sources'][row['source']]}/{row['path']}"
        if not url.startswith('tablet://stock/'):
            rows.append((url, row['sha256'], int(row['bytes'])))
    return rows


# ---- Apple CDN IPSW range fetcher (Python 3.9+ stdlib only) -------------------------------------------------

def _apple_range(url, start, end, total=None, proxies=None):
    hdrs = {'Accept-Encoding': 'identity', 'User-Agent': 'fetch-inputs/1', 'Range': f'bytes={start}-{end}'}
    last_err = None
    for attempt in range(1, RETRIES + 1):
        try:
            req = urllib.request.Request(official_apple_url(url), headers=hdrs)
            with open_apple(req, proxies=proxies, timeout=60) as resp:
                official_apple_url(resp.geturl())
                if getattr(resp, 'status', 200) != 206 or (
                        total and resp.headers.get('Content-Range') != f'bytes {start}-{end}/{total}'):
                    raise OSError(f'unexpected range status {getattr(resp, "status", None)}')
                buf = bytearray()
                while True:
                    chunk = resp.read(READ_CHUNK)
                    if not chunk:
                        break
                    buf += chunk
                if len(buf) != end - start + 1:
                    raise OSError('short range response')
                return bytes(buf)
        except (OSError, http.client.HTTPException) as err:
            last_err = err
            if isinstance(err, urllib.error.HTTPError) and err.code < 500:
                break
            if attempt < RETRIES:
                time.sleep(min(15, 1 + 2 ** attempt))
    raise StageError(f'Apple CDN range {start}-{end} failed: {last_err}')


def _apple_ipsw_entries(ipsw_pin, proxies=None):
    url = ipsw_pin['url']
    req = urllib.request.Request(official_apple_url(url), headers={'Accept-Encoding': 'identity', 'User-Agent': 'fetch-inputs/1'},
                                 method='HEAD')
    with open_apple(req, proxies=proxies, timeout=60) as resp:
        official_apple_url(resp.geturl())
        size = int(resp.headers['Content-Length'])
        server_sha = resp.headers.get('x-amz-meta-digest-sha256')
    if (size, server_sha) != (ipsw_pin['size'], ipsw_pin['server_sha256']):
        raise StageError(f'Apple IPSW at {url} changed on server ({size}, {server_sha})')
    tail_start = max(0, size - (1 << 16) - 22)
    tail = _apple_range(url, tail_start, size - 1, size, proxies=proxies)
    at = tail.rfind(b'PK\x05\x06')
    if at < 0:
        raise StageError('Apple IPSW missing ZIP end of central directory')
    count, cd_size, cd_offset = struct.unpack_from('<HII', tail, at + 10)
    if count == 0xffff or cd_size == 0xffffffff or cd_offset == 0xffffffff:
        locator = tail.rfind(b'PK\x06\x07', 0, at)
        (record_at,) = struct.unpack_from('<Q', tail, locator + 8)
        record = _apple_range(url, record_at, record_at + 55, size, proxies=proxies)
        if record[:4] != b'PK\x06\x06':
            raise StageError('Apple IPSW bad ZIP64 end of central directory')
        count, cd_size, cd_offset = struct.unpack_from('<QQQ', record, 32)
    directory = _apple_range(url, cd_offset, cd_offset + cd_size - 1, size, proxies=proxies)
    entries, pos = {}, 0
    while pos < len(directory):
        if directory[pos:pos + 4] != b'PK\x01\x02':
            raise StageError('Apple IPSW bad central directory entry')
        method, crc, csize, usize = struct.unpack_from('<H4xIII', directory, pos + 10)
        nlen, elen, clen = struct.unpack_from('<HHH', directory, pos + 28)
        (offset,) = struct.unpack_from('<I', directory, pos + 42)
        name = directory[pos + 46:pos + 46 + nlen].decode('utf-8')
        extra, e = directory[pos + 46 + nlen:pos + 46 + nlen + elen], 0
        while e + 4 <= len(extra):
            tag, length = struct.unpack_from('<HH', extra, e)
            if tag == 1:
                vals = list(struct.unpack_from('<' + 'Q' * (length // 8), extra, e + 4))
                if usize == 0xffffffff:
                    usize = vals.pop(0)
                if csize == 0xffffffff:
                    csize = vals.pop(0)
                if offset == 0xffffffff:
                    offset = vals.pop(0)
            e += 4 + length
        entries[name] = {'header': offset, 'method': method, 'compressed': csize, 'bytes': usize, 'crc32': f'{crc:08x}'}
        pos += 46 + nlen + elen + clen
    return entries


def _aea_fcs_key_url(archive_path):
    with open(archive_path, 'rb') as f:
        header = f.read(12)
        if len(header) < 12:
            raise StageError('truncated AEA archive')
        magic, _profile, size = struct.unpack('<4sII', header)
        if magic != b'AEA1' or size > (1 << 20):
            raise StageError('invalid AEA archive header')
        auth = f.read(size)
    at = 0
    values = {}
    while at < len(auth):
        (length,) = struct.unpack_from('<I', auth, at)
        if length < 5 or at + length > len(auth):
            raise StageError('invalid AEA metadata entry')
        k, sep, v = auth[at + 4:at + length].partition(b'\0')
        if not sep:
            raise StageError('invalid AEA metadata key')
        values[k.decode('utf-8', 'replace')] = v
        at += length
    raw_url = values.get('com.apple.wkms.fcs-key-url')
    if not raw_url:
        raise StageError('AEA archive has no com.apple.wkms.fcs-key-url')
    return official_apple_url(raw_url.decode('utf-8'))


def _remember_sidecar(path, sha256_hex):
    st = path.stat()
    path.with_name(path.name + '.sha256').write_text(
        json.dumps({'bytes': st.st_size, 'mtime_ns': st.st_mtime_ns, 'sha256': sha256_hex}) + '\n')


def _present_with_sidecar(path, size, sha256_hex):
    if not path.is_file() or path.is_symlink() or path.stat().st_size != size:
        return False
    sidecar = path.with_name(path.name + '.sha256')
    st = path.stat()
    if sidecar.is_file():
        try:
            if json.loads(sidecar.read_text()) == {'bytes': st.st_size, 'mtime_ns': st.st_mtime_ns, 'sha256': sha256_hex}:
                return True
        except ValueError:
            pass
    if sha256_file(path) == sha256_hex:
        _remember_sidecar(path, sha256_hex)
        return True
    return False


def stage_apple_members(pins_data, cache_dir, components, proxies=None, apple_mirror=None, jobs=4):
    """Download and verify pinned Apple IPSW members (+ WKMS .fcs.pem keys for AEA members) into
    CACHE_DIR/apple/<build>/."""
    ipsw_pin = pins_data['ipsw']
    build = ipsw_pin['build']
    by_comp = {m['component']: m for m in pins_data['members']}
    out_dir = Path(cache_dir) / 'apple' / build
    out_dir.mkdir(parents=True, exist_ok=True)
    entries = None

    for comp in components:
        pin = by_comp[comp]
        final = out_dir / pin['file']
        if not _present_with_sidecar(final, pin['size'], pin['sha256']):
            if apple_mirror:
                src_dir = Path(apple_mirror)
                candidate = (src_dir / build / pin['file']) if (src_dir / build / pin['file']).is_file() else (src_dir / pin['file'])
                download_verified(candidate, final, pin['sha256'], expected_size=pin['size'])
                _remember_sidecar(final, pin['sha256'])
            else:
                if entries is None:
                    entries = _apple_ipsw_entries(ipsw_pin, proxies=proxies)
                entry = entries.get(pin['path'])
                if not entry or (entry['bytes'], entry['crc32']) != (pin['size'], pin['crc32']):
                    raise StageError(f"IPSW entry mismatch for {pin['path']}")
                total = entry['compressed']
                local_hdr = _apple_range(ipsw_pin['url'], entry['header'], entry['header'] + 29, ipsw_pin['size'], proxies=proxies)
                if local_hdr[:4] != b'PK\x03\x04':
                    raise StageError(f"IPSW missing local ZIP header for {pin['path']}")
                local_method, = struct.unpack_from('<H', local_hdr, 8)
                nlen, elen = struct.unpack_from('<HH', local_hdr, 26)
                if local_method != entry['method']:
                    raise StageError(f"IPSW method changed for {pin['path']}")
                data_start = entry['header'] + 30 + nlen + elen
                part = out_dir / (pin['file'] + '.part')
                state_path = out_dir / (pin['file'] + '.part.json')
                state = {}
                if part.is_file() and state_path.is_file():
                    try:
                        state = json.loads(state_path.read_text())
                    except ValueError:
                        state = {}
                if state.get('path') != pin['path'] or state.get('chunk') != RANGE_CHUNK or state.get('bytes') != total:
                    state = {}
                chunks = (total + RANGE_CHUNK - 1) // RANGE_CHUNK
                done = set(state.get('done', ()))
                missing = [i for i in range(chunks) if i not in done]
                need_bytes = sum(min(RANGE_CHUNK, total - i * RANGE_CHUNK) for i in missing)
                raw_esp_free = esp_free_bytes_for(out_dir)
                avail_free = raw_esp_free if raw_esp_free is not None else shutil.disk_usage(out_dir).free
                headroom = (64 << 20) if raw_esp_free is not None else (256 << 20)
                vol_label = 'ESP' if raw_esp_free is not None else 'Shared'
                if avail_free < need_bytes + headroom:
                    raise StageError(f'not enough free space on {vol_label} for {pin["file"]} ({need_bytes >> 20} MiB needed)')
                log(f"downloading Apple {comp} ({pin['file']}, {total >> 20} MiB)...")
                lock = threading.Lock()
                errors = []
                queue = list(missing)
                fd = os.open(part, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o644)

                def save_state():
                    tmp_s = state_path.with_name(state_path.name + '.new')
                    tmp_s.write_text(json.dumps({'path': pin['path'], 'start': data_start, 'chunk': RANGE_CHUNK,
                                                 'bytes': total, 'done': sorted(done)}))
                    os.replace(tmp_s, state_path)

                def worker():
                    while not errors:
                        with lock:
                            if not queue:
                                return
                            idx = queue.pop(0)
                        first = idx * RANGE_CHUNK
                        length = min(RANGE_CHUNK, total - first)
                        try:
                            blob = _apple_range(ipsw_pin['url'], data_start + first, data_start + first + length - 1,
                                                ipsw_pin['size'], proxies=proxies)
                            if os.pwrite(fd, blob, first) != length:
                                raise OSError('short pwrite')
                            with lock:
                                done.add(idx)
                                save_state()
                        except Exception as err:  # noqa: BLE001
                            errors.append(err)
                            return

                try:
                    os.ftruncate(fd, total)
                    save_state()
                    workers = [threading.Thread(target=worker, daemon=True) for _ in range(max(1, min(jobs, len(missing) or 1)))]
                    for w in workers:
                        w.start()
                    for w in workers:
                        w.join()
                    os.fsync(fd)
                finally:
                    os.close(fd)
                if errors or len(done) != chunks:
                    raise StageError(f"{pin['file']}: download incomplete ({errors[0] if errors else 'missing chunks'})")

                crc, sha, size = 0, hashlib.sha256(), 0
                if entry['method'] == 8:
                    inflated = final.with_name(final.name + '.inflate')
                    eng = zlib.decompressobj(-15)
                    with open(part, 'rb') as src, open(inflated, 'wb') as dst:
                        while True:
                            blk = src.read(16 << 20)
                            if not blk:
                                break
                            dec = eng.decompress(blk)
                            crc, size = zlib.crc32(dec, crc), size + len(dec)
                            sha.update(dec)
                            dst.write(dec)
                        dec = eng.flush()
                        crc, size = zlib.crc32(dec, crc), size + len(dec)
                        sha.update(dec)
                        dst.write(dec)
                    content_path = inflated
                elif entry['method'] == 0:
                    content_path = part
                    with open(part, 'rb') as src:
                        while True:
                            blk = src.read(16 << 20)
                            if not blk:
                                break
                            crc, size = zlib.crc32(blk, crc), size + len(blk)
                            sha.update(blk)
                else:
                    raise StageError(f"{pin['file']}: unsupported ZIP method {entry['method']}")

                found_sha = sha.hexdigest()
                if size != pin['size'] or f'{crc:08x}' != pin['crc32'] or found_sha != pin['sha256']:
                    for p in {part, content_path, state_path}:
                        Path(p).unlink(missing_ok=True)
                    raise StageError(f"{pin['file']}: verification failed (sha256 {found_sha}, expected {pin['sha256']})")
                os.replace(content_path, final)
                part.unlink(missing_ok=True)
                state_path.unlink(missing_ok=True)
                _remember_sidecar(final, found_sha)

        if pin['file'].endswith('.aea'):
            keys_dir = out_dir / 'keys'
            keys_dir.mkdir(exist_ok=True)
            pem_dest = keys_dir / (pin['file'] + '.fcs.pem')
            if not (pem_dest.is_file() and pem_dest.stat().st_size > 0):
                if apple_mirror:
                    src_dir = Path(apple_mirror)
                    for cand in (src_dir / build / 'keys' / pem_dest.name, src_dir / 'keys' / pem_dest.name):
                        if cand.is_file():
                            shutil.copyfile(cand, pem_dest)
                            break
                if not pem_dest.is_file():
                    key_url = _aea_fcs_key_url(final)
                    req = urllib.request.Request(key_url, headers={'Accept-Encoding': 'identity'})
                    with open_apple(req, proxies=proxies, timeout=60) as resp:
                        official_apple_url(resp.geturl())
                        pem_bytes = resp.read(1 << 16)
                    if b'BEGIN' not in pem_bytes:
                        raise StageError(f'invalid FCS PEM response for {pin["file"]}')
                    tmp_pem = pem_dest.with_name(pem_dest.name + '.new')
                    tmp_pem.write_bytes(pem_bytes)
                    os.replace(tmp_pem, pem_dest)


# ---- ESP installer environment atomic updater (mirrors tooling/installer/environment.py) --------------------

def env_directory(version, cmdline):
    m = re.search(r'(?:^|\s)piano[.]initrd_sha256=([0-9a-f]{64})(?!\S)', cmdline)
    if not m:
        raise StageError('cmdline missing piano.initrd_sha256')
    return f'{INSTALLER_DIR}/{version}-{m.group(1)[:8]}'


def installer_directory(menu_text):
    if tomllib is not None:
        entry = next((e for e in tomllib.loads(menu_text).get('entry', ()) if e.get('id') == INSTALLER_ID), None)
        return entry and str(PurePosixPath('/EFI/UniXNU', entry['path']).parent).lstrip('/')
    blocks = re.split(r'^(?=[ \t]*\[)', menu_text, flags=re.M)
    for blk in blocks:
        if re.search(rf'^\s*id\s*=\s*["\']{INSTALLER_ID}["\']', blk, re.M):
            m = re.search(r'^\s*path\s*=\s*["\']([^"\']+)["\']', blk, re.M)
            if m:
                return str(PurePosixPath('/EFI/UniXNU', m.group(1)).parent).lstrip('/')
    return None


def set_installer(text, directory, cmdline):
    folder = PurePosixPath(directory).relative_to('EFI/UniXNU').as_posix()
    want = [('id', INSTALLER_ID), ('title', 'Install and update'), ('type', 'linux'),
            *((k, f'{folder}/{name}') for k, name in ENTRY_KEYS), ('args', cmdline.strip())]
    lines = {k: f'{k} = {json.dumps(v)}\n' for k, v in want}
    blocks = re.split(r'^(?=[ \t]*\[)', text, flags=re.M)
    at = next((i for i, blk in enumerate(blocks)
               if re.search(rf'^\s*id\s*=\s*["\']{INSTALLER_ID}["\']', blk, re.M)), None)
    if at is None:
        blocks.append('\n[[entry]]\n' + ''.join(lines[k] for k, _ in want))
    else:
        for k, line in lines.items():
            found = re.compile(rf'^[ \t]*{k}[ \t]*=.*\n?', re.M)
            if found.search(blocks[at]):
                blocks[at] = found.sub(lambda _m, rep=line: rep, blocks[at])
            else:
                blocks[at] = blocks[at].replace(lines['id'], lines['id'] + line)
    updated = ''.join(blocks)
    if tomllib is not None:
        want_dict = dict(want)
        old_t, new_t = tomllib.loads(text), tomllib.loads(updated)
        others = lambda menu: [e for e in menu.get('entry', ()) if e.get('id') != INSTALLER_ID]  # noqa: E731
        if ([e for e in new_t.get('entry', ()) if e.get('id') == INSTALLER_ID] != [want_dict]
                or others(new_t) != others(old_t)
                or dict(new_t, entry=0) != dict(old_t, entry=0)):
            raise StageError('could not update maint-linux entry in unixnu.toml cleanly')
    return updated


def _atomic_put_verified(root, rel, data):
    target = Path(root) / rel
    want_sha = sha256_bytes(data)
    if target.is_file() and sha256_file(target) == want_sha:
        return
    target.parent.mkdir(parents=True, exist_ok=True)
    staged = target.with_name(target.name + '.NEW')
    with open(staged, 'wb') as out:
        out.write(data)
        out.flush()
        os.fsync(out.fileno())
    os.replace(staged, target)
    if sha256_file(target) != want_sha:
        raise StageError(f'{rel} read-back SHA-256 mismatch on ESP')


def _drop_old_envs(root, *kept):
    inst_root = Path(root) / INSTALLER_DIR
    if not inst_root.is_dir():
        return
    keep_set = set(INSTALLER_KEEP) | {k for k in kept if k}
    for path in sorted(inst_root.iterdir()):
        if path.is_dir() and path.relative_to(root).as_posix() not in keep_set:
            shutil.rmtree(path)


def running_version():
    """The running version as the boot line names it (piano-update.sh running); '': installed from the Mac."""
    line = subprocess.run(['sysctl', '-n', 'kern.bootargs'], capture_output=True, text=True).stdout
    return ([word.partition('=')[2] for word in line.split() if word.startswith('piano-version=')] or [''])[-1]


def drop_stale_updates(esp_root, version):
    """Remove the programs (70 MB a version) of updates that are over from EFI/UniXNU/Update. What stays: VERSION's, which is being staged,
    the running version's, and those of the version state.json has macOS install, which may still be waiting for their start."""
    updates = Path(esp_root) / ESP_UPDATES_REL
    try:
        waiting = json.loads((updates / 'state.json').read_text(encoding='utf-8'))['default']['version']
    except (OSError, ValueError, KeyError, TypeError):
        return      # nothing says what still waits
    for path in sorted(updates.iterdir()):
        if path.is_dir() and path.name not in (version, running_version(), waiting):
            log(f'removing {ESP_UPDATES_REL}/{path.name}, left by an earlier update')
            shutil.rmtree(path)


def update_esp_installer(esp_root, version, inspected, auto_update=None, esp_free_bytes=None):
    """Atomically write unpacked Image/initramfs.img/piano.dtb/cmdline to ESP and point unixnu.toml's maint-linux
    entry at it before removing the previous environment."""
    esp_root = Path(esp_root)
    menu_path = esp_root / MENU_REL
    if not menu_path.is_file():
        raise StageError(f'no {MENU_REL} found at {esp_root}')
    drop_stale_updates(esp_root, version)
    directory = env_directory(version, inspected['cmdline'])
    env_files = inspected['env_files']
    menu_text = menu_path.read_text(encoding='utf-8')
    used = installer_directory(menu_text)

    needed_bytes = sum(len(data) for name, data in env_files.items()
                       if not (esp_root / directory / name).is_file())
    raw_free = esp_free_bytes_for(esp_root, explicit_free_bytes=esp_free_bytes)
    if raw_free is not None:
        inst_root = esp_root / INSTALLER_DIR
        keep_before = set(INSTALLER_KEEP) | {k for k in (used, directory) if k}
        reclaim_before = 0
        if inst_root.is_dir():
            for child in inst_root.iterdir():
                if child.is_dir() and child.relative_to(esp_root).as_posix() not in keep_before:
                    reclaim_before += _tree_cluster_bytes(child, PAGE)
        if needed_bytes + 4 * PAGE > raw_free + reclaim_before:
            raise StageError(f'ESP needs {(needed_bytes + 4 * PAGE) >> 20} MiB free for new installer environment')
    else:
        stat = os.statvfs(esp_root)
        needed_blocks = 4 + -(-needed_bytes // stat.f_frsize)
        if needed_blocks > stat.f_bavail:
            raise StageError(f'ESP needs {needed_blocks * stat.f_frsize >> 20} MiB free for new installer environment')

    _drop_old_envs(esp_root, used, directory)
    for name in ENV_NAMES:
        _atomic_put_verified(esp_root, f'{directory}/{name}', env_files[name])
    updated_menu = set_installer(menu_text, directory, inspected['cmdline'])
    if used != directory or updated_menu != menu_text:
        _atomic_put_verified(esp_root, MENU_REL, updated_menu.encode('utf-8'))
    if auto_update is not None:
        _atomic_put_verified(esp_root, AUTO_UPDATE_REL,
                             (json.dumps(auto_update, indent=2, sort_keys=True) + '\n').encode('utf-8'))
    _drop_old_envs(esp_root, directory)
    return directory


EFI_CONTENT = ('EFI', 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B')


def _find_macos_esp_device():
    """The BSD names (disk0s1) of the EFI partitions, from the kernel's device table. Not diskutil: it asks storagekitd, and when
    that service loses a disk notification early in a boot, diskutil never answers and the update stands still (W-467)."""
    try:
        raw = subprocess.run(['/usr/sbin/ioreg', '-a', '-r', '-c', 'IOMedia', '-d', '1'], stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, timeout=30, check=True).stdout
        media = plistlib.loads(raw) if raw.strip() else ()
    except (OSError, subprocess.SubprocessError, ValueError, ExpatError):
        return []
    return [entry['BSD Name'] for entry in media
            if entry.get('BSD Name') and (str(entry.get('Content', '')).upper() in EFI_CONTENT
                                          or str(entry.get('IORegistryEntryName', '')).lower() in ('esp', 'efi', 'pianoesp'))]


def inspect_macos_shared_volume(userland_root=''):
    """Inspect /Volumes/Shared on running macOS:
    - absent or temporary ESP bridge (/Volumes/Shared/EFI/UniXNU) -> present=False
    - <= 8 GiB with zero non-system user files -> default_keep=False (reclaim & merge)
    - > 8 GiB (custom Shared) or contains user files -> default_keep=True."""
    prefix = Path(userland_root) if userland_root else Path('/')
    shared_dir = prefix / 'Volumes/Shared'
    if not shared_dir.is_dir() or (shared_dir / 'EFI/UniXNU').is_dir():
        return {'present': False, 'size_bytes': 0, 'has_user_files': False, 'default_keep': False}
    try:
        st = os.statvfs(shared_dir)
        size_bytes = int(st.f_blocks) * int(st.f_frsize)
    except OSError:
        return {'present': True, 'size_bytes': 0, 'has_user_files': False, 'default_keep': True}
    has_user_files = False
    try:
        for entry in shared_dir.iterdir():
            if entry.name in SYSTEM_SHARED_ENTRIES or entry.name.startswith('._'):
                continue
            if entry.is_file() or entry.is_symlink():
                has_user_files = True
                break
            if entry.is_dir():
                if any(sub.name != '.DS_Store' and not sub.name.startswith('._') and (sub.is_file() or sub.is_symlink())
                       for sub in entry.rglob('*')):
                    has_user_files = True
                    break
    except OSError:
        has_user_files = True
    default_keep = bool(size_bytes > STOCK_SHARED_MAX_BYTES or has_user_files)
    return {
        'present': True,
        'size_bytes': size_bytes,
        'has_user_files': has_user_files,
        'default_keep': default_keep,
    }


def relabel_fat32_volume(device_path, new_label='PIANOESP'):
    """Update the 11-byte FAT32 BPB label and root-directory ATTR_VOLUME_ID entry on an unmounted FAT32 slice."""
    padded = new_label.upper().encode('ascii')[:11].ljust(11, b' ')
    with open(device_path, 'r+b', buffering=0) as fh:
        bpb = bytearray(os.pread(fh.fileno(), 4096, 0))
        if bpb[82:90] != b'FAT32   ':
            return False
        bps, = struct.unpack_from('<H', bpb, 11)
        spc = bpb[13]
        reserved, = struct.unpack_from('<H', bpb, 14)
        nfats = bpb[16]
        fatsz, = struct.unpack_from('<I', bpb, 36)
        root_clus, = struct.unpack_from('<I', bpb, 44)
        bpb[71:82] = padded
        os.pwrite(fh.fileno(), bytes(bpb), 0)
        if bps >= 512 and spc >= 1 and root_clus >= 2:
            clus_bytes = bps * spc
            data_off = (reserved + nfats * fatsz) * bps
            root_off = data_off + (root_clus - 2) * clus_bytes
            root_buf = bytearray(os.pread(fh.fileno(), clus_bytes, root_off))
            for off in range(0, clus_bytes, 32):
                first = root_buf[off]
                if first == 0x00:
                    break
                if first == 0xe5:
                    continue
                attr = root_buf[off + 11]
                if attr != 0x0f and (attr & 0x08):
                    root_buf[off:off + 11] = padded
                    os.pwrite(fh.fileno(), bytes(root_buf), root_off)
                    break
        os.fsync(fh.fileno())
    return True


def _mount_esp_nobrowse(ident, mount_dir):
    """Mount /dev/IDENT privately with -o nobrowse so no external drive icon ever appears on the macOS Desktop.
    Run fsck_msdos -y on the raw slice first: a dirty FAT32 bit left by UEFI boot_slot writes makes a mount refuse.
    Only for a system without piano-esp-fat (open_hidden_esp); it fails where the kernel has no lifs (up to v1.3.7)."""
    fsck = Path('/sbin/fsck_msdos')
    if fsck.is_file():
        try:
            subprocess.run([str(fsck), '-y', f'/dev/r{ident}'],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
        except (OSError, subprocess.SubprocessError):
            pass
    try:
        return subprocess.run(['/sbin/mount_msdos', '-o', 'nobrowse', f'/dev/{ident}', str(mount_dir)],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30).returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def _unmount_private(mount_dir):
    for cmd in (['/sbin/umount', str(mount_dir)], ['/sbin/umount', '-f', str(mount_dir)]):
        if subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30).returncode == 0:
            return


def _find_esp_fat_tool(userland_root=''):
    here = Path(__file__).resolve().parent
    prefix = Path(userland_root) if userland_root else Path('/')
    candidates = [
        os.environ.get('PIANO_ESP_FAT', ''),
        str(prefix / 'usr/local/libexec/piano-update/piano-esp-fat'),
        str(here / 'piano-esp-fat'),
        str(here.parent / 'native/piano-esp-fat/piano-esp-fat'),
    ]
    for cand in candidates:
        if cand and Path(cand).is_file() and os.access(cand, os.X_OK):
            return Path(cand)
    return None


def _raw_esp_device_path(ident):
    s = str(ident)
    if s.startswith('/') or Path(s).exists():
        if s.startswith('/dev/disk'):
            rdev = '/dev/rdisk' + s[len('/dev/disk'):]
            if Path(rdev).exists():
                return rdev
        return s
    return f'/dev/r{s}'


def _snapshot_esp_tree(mnt):
    mnt = Path(mnt)
    files = {}
    dirs = set()
    for p in sorted(mnt.rglob('*')):
        rel = p.relative_to(mnt).as_posix()
        if p.is_symlink():
            continue
        if p.is_dir():
            dirs.add(rel)
        elif p.is_file():
            if p.name.endswith(('.part', '.part.json', '.new', '.NEW', '.inflate')):
                continue
            st = p.stat()
            files[rel] = (st.st_size, st.st_mtime_ns, sha256_file(p))
    return files, dirs


def _open_raw_esp_staged(fat_tool, raw_dev, mnt):
    fsck = Path('/sbin/fsck_msdos')
    if fsck.is_file():
        try:
            subprocess.run([str(fsck), '-y', str(raw_dev)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
        except (OSError, subprocess.SubprocessError):
            pass
    info_res = subprocess.run([str(fat_tool), 'info', str(raw_dev)],
                              capture_output=True, text=True, timeout=30)
    if info_res.returncode != 0:
        return None
    try:
        info = json.loads(info_res.stdout)
    except ValueError:
        return None
    if not info.get('has_unixnu'):
        return None
    has_menu = subprocess.run([str(fat_tool), 'exists', str(raw_dev), MENU_REL],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)
    if has_menu.returncode != 0:
        return None

    subprocess.run([str(fat_tool), 'get', str(raw_dev), MENU_REL, str(Path(mnt) / MENU_REL)],
                   check=True, capture_output=True, text=True, timeout=30)
    subprocess.run([str(fat_tool), 'extract', '--if-exists', '--exclude', 'backup',
                    str(raw_dev), INSTALLER_DIR, str(Path(mnt) / INSTALLER_DIR)],
                   check=True, capture_output=True, text=True, timeout=120)
    subprocess.run([str(fat_tool), 'extract', '--if-exists',
                    str(raw_dev), ESP_CACHE_REL, str(Path(mnt) / ESP_CACHE_REL)],
                   check=True, capture_output=True, text=True, timeout=180)
    # Whole, for drop_stale_updates: what goes from this copy counts as free and goes from the partition before anything is written.
    subprocess.run([str(fat_tool), 'extract', '--if-exists', '--exclude', 'shared-migrated.tar', '--exclude', 'package.tar',
                    str(raw_dev), ESP_UPDATES_REL, str(Path(mnt) / ESP_UPDATES_REL)],
                   check=True, capture_output=True, text=True, timeout=180)
    return info


def _replay_raw_esp_changes(fat_tool, raw_dev, mnt, before_files, before_dirs):
    mnt = Path(mnt)
    after_files, after_dirs = _snapshot_esp_tree(mnt)

    removed_dirs_all = sorted(before_dirs - after_dirs)
    top_removed_dirs = []
    for d in removed_dirs_all:
        if not any(d.startswith(parent + '/') for parent in top_removed_dirs):
            top_removed_dirs.append(d)

    removed_files = [
        rel for rel in sorted(set(before_files) - set(after_files))
        if not any(rel.startswith(d + '/') for d in top_removed_dirs)
    ]

    early_rm = [p for p in (*top_removed_dirs, *removed_files) if not p.startswith(INSTALLER_DIR + '/')]
    late_rm = [p for p in (*top_removed_dirs, *removed_files) if p.startswith(INSTALLER_DIR + '/')]

    changed_files = [
        rel for rel, meta in sorted(after_files.items())
        if before_files.get(rel) is None or before_files[rel][2] != meta[2]
    ]
    tail_commits = [rel for rel in (MENU_REL, AUTO_UPDATE_REL) if rel in changed_files]
    body_puts = [rel for rel in changed_files if rel not in (MENU_REL, AUTO_UPDATE_REL)]

    def run_fat(args, timeout=300):
        res = subprocess.run([str(fat_tool), *args], capture_output=True, text=True, timeout=timeout)
        if res.returncode != 0:
            detail = (res.stderr or res.stdout).strip()
            raise StageError(f'piano-esp-fat {" ".join(args[:2])} failed: {detail}')

    for rel in early_rm:
        run_fat(['rm', '--recursive', str(raw_dev), rel], timeout=60)

    rem_free = esp_free_bytes_for(mnt)
    if rem_free is not None and rem_free < 0:
        raise StageError('not enough free space on hidden ESP for staged release files')

    for rel in (*body_puts, *tail_commits):
        run_fat(['put', str(raw_dev), str(mnt / rel), rel], timeout=300)

    for rel in late_rm:
        run_fat(['rm', '--recursive', str(raw_dev), rel], timeout=60)

    fsck = Path('/sbin/fsck_msdos')
    if fsck.is_file() and (early_rm or body_puts or tail_commits or late_rm):
        chk = subprocess.run([str(fsck), '-n', str(raw_dev)], capture_output=True, text=True, timeout=60)
        if chk.returncode != 0:
            raise StageError(f'post-write fsck_msdos -n failed on {raw_dev}: {(chk.stdout + chk.stderr).strip()[-240:]}')


@contextmanager
def open_hidden_esp(esp_root=None, userland_root=''):
    """Yield a writable ESP root directory: piano-esp-fat's raw FAT32 staging (ordered writes) wherever the tool is installed,
    or the partition mounted privately (-o nobrowse) where it is not. mount_msdos works since W-548, so the order matters."""
    if esp_root is not None:
        yield Path(esp_root)
        return
    prefix = Path(userland_root) if userland_root else Path('/')
    for candidate in (prefix / 'private/var/piano/esp-mount', prefix / 'Volumes/ESP', prefix / 'Volumes/EFI'):
        if (candidate / MENU_REL).is_file() and os.access(candidate, os.W_OK):
            yield candidate
            return
    env_esp_dev = os.environ.get('PIANO_ESP_DEVICE', '').strip()
    if userland_root and not env_esp_dev:
        fallback = prefix / 'Volumes/Shared'
        if fallback.is_dir():
            yield None
            return
        raise StageError('no mounted ESP directory found under PIANO_USERLAND_ROOT (pass --esp-root)')
    stage_parent = (prefix / 'private/var/piano') if (prefix / 'private/var/piano').is_dir() else None
    candidates = [env_esp_dev] if env_esp_dev else (_find_macos_esp_device() or ())
    fat_tool = _find_esp_fat_tool(userland_root=userland_root)
    for ident in candidates:
        mnt = Path(tempfile.mkdtemp(prefix='.esp-stage-', dir=stage_parent))
        mnt_resolved = mnt.resolve()
        mounted = False
        raw_mode = False
        try:
            is_image_file = Path(str(ident)).is_file()
            if fat_tool is None and not is_image_file:
                mounted = _mount_esp_nobrowse(ident, mnt)
                if mounted and (mnt / MENU_REL).is_file():
                    yield mnt
                    return
                if mounted:
                    _unmount_private(mnt)
                    mounted = False

            if fat_tool is not None:
                raw_dev = _raw_esp_device_path(ident)
                info = _open_raw_esp_staged(fat_tool, raw_dev, mnt)
                if info is not None and (mnt / MENU_REL).is_file():
                    raw_mode = True
                    cb = int(info.get('cluster_bytes') or PAGE)
                    before_files, before_dirs = _snapshot_esp_tree(mnt)
                    _RAW_ESP_MOUNTS[mnt_resolved] = {
                        'free_bytes': int(info['free_bytes']),
                        'cluster_bytes': cb,
                        'initial_cluster_bytes': _tree_cluster_bytes(mnt, cb),
                        'raw_dev': str(raw_dev),
                    }
                    yield mnt
                    _replay_raw_esp_changes(fat_tool, raw_dev, mnt, before_files, before_dirs)
                    return
        finally:
            _RAW_ESP_MOUNTS.pop(mnt_resolved, None)
            if mounted:
                _unmount_private(mnt)
            if raw_mode:
                shutil.rmtree(mnt, ignore_errors=True)
            else:
                try:
                    mnt.rmdir()
                except OSError:
                    shutil.rmtree(mnt, ignore_errors=True)
    raise StageError('could not locate or mount internal ESP partition (pass --esp-root)')


def apply_esp_update_macos(version, inspected, esp_root=None, userland_root='', auto_update=None, esp_free_bytes=None):
    """Update EFI/UniXNU/Installer/ on ESP using an explicit ESP_ROOT or a private -o nobrowse / raw-FAT32 mount."""
    try:
        with open_hidden_esp(esp_root=esp_root, userland_root=userland_root) as mnt:
            if mnt is None:
                return None
            return update_esp_installer(mnt, version, inspected, auto_update=auto_update, esp_free_bytes=esp_free_bytes)
    except StageError:
        if esp_root is None and userland_root and not os.environ.get('PIANO_ESP_DEVICE', '').strip():
            return None
        raise


# ---- Release resolution & full pre-reboot staging pipeline --------------------------------------------------

def resolve_release(version=None, source=None, releases_url=RELEASES_API, proxies=None):
    """Resolve target release metadata: local directory, direct release base URL, or GitHub Releases API."""
    if source:
        src_path = Path(source)
        if not re.match(r'^https?://', str(source)) and src_path.is_dir():
            manifest = json.loads((src_path / 'prebuilt-manifest.json').read_text(encoding='utf-8'))
            ver = manifest['version']
            return {
                'version': ver,
                'local_dir': src_path,
                'sums_url': str(src_path / 'PREBUILT-SHA256SUMS'),
                'base_url': str(src_path),
            }
        base = str(source).rstrip('/')
        ver = (version or '').lstrip('vV')
        return {
            'version': ver,
            'local_dir': None,
            'sums_url': f'{base}/PREBUILT-SHA256SUMS',
            'base_url': base,
        }

    if version:
        clean = version.strip().removeprefix('v').removeprefix('V')
        base = f'{DEFAULT_RELEASE_BASE}/v{clean}'
        return {
            'version': clean,
            'local_dir': None,
            'sums_url': f'{base}/PREBUILT-SHA256SUMS',
            'base_url': base,
        }

    api_timeout = 20 if (releases_url != RELEASES_API or proxies) else 5
    entries = None
    api_err = None
    try:
        raw = fetch_bytes(releases_url, proxies=proxies, timeout=api_timeout, allow_mirrors=False,
                          headers={'Accept': 'application/vnd.github+json'})
        entries = json.loads(raw.decode('utf-8'))
    except (StageError, ValueError) as err:
        if releases_url != RELEASES_API:
            raise
        api_err = err
    best = None
    for entry in entries if isinstance(entries, list) else ():
        if not isinstance(entry, dict) or entry.get('draft'):
            continue
        tag = entry.get('tag_name') or ''
        parsed = parse_version(tag)
        if not parsed:
            continue
        assets = {a.get('name'): a.get('browser_download_url')
                  for a in (entry.get('assets') or ()) if isinstance(a, dict)}
        if not (assets.get('PREBUILT-SHA256SUMS') and assets.get('installer.img')):
            continue
        ver = tag.strip().removeprefix('v').removeprefix('V')
        base = assets['installer.img'].rsplit('/', 1)[0]
        cand = (parsed, {
            'version': ver,
            'local_dir': None,
            'sums_url': assets['PREBUILT-SHA256SUMS'],
            'base_url': base,
            'assets': assets,
        })
        if best is None or cand[0] > best[0]:
            best = cand
    if best:
        return best[1]
    if releases_url == RELEASES_API:
        try:
            ver_raw = fetch_bytes(RAW_MAIN_VERSION, proxies=proxies, timeout=12, allow_mirrors=True).decode('utf-8').strip()
            clean = ver_raw.removeprefix('v').removeprefix('V')
            if parse_version(clean):
                base = f'{DEFAULT_RELEASE_BASE}/v{clean}'
                sums_probe = fetch_bytes(f'{base}/PREBUILT-SHA256SUMS', proxies=proxies, timeout=15, allow_mirrors=True).decode('utf-8')
                parsed_sums = parse_sha256sums(sums_probe)
                if 'installer.img' in parsed_sums and 'prebuilt-manifest.json' in parsed_sums:
                    return {
                        'version': clean,
                        'local_dir': None,
                        'sums_url': f'{base}/PREBUILT-SHA256SUMS',
                        'base_url': base,
                    }
        except StageError:
            pass
    if api_err is not None:
        raise api_err
    raise StageError('no valid release with installer.img and PREBUILT-SHA256SUMS found on GitHub Releases')


def clean_stale_cache(cache_dir, keep_sums):
    """Remove outdated top-level prebuilt archives/installer.img from previous releases while keeping shared
    content-addressed uefi/<sha256> and apple/<build>/ caches intact."""
    cache_dir = Path(cache_dir)
    if not cache_dir.is_dir():
        return
    for name in ('installer.img', 'prebuilt-manifest.json', *ARCHIVE_NAMES):
        path = cache_dir / name
        if path.is_file():
            want = keep_sums.get(name)
            if not want or sha256_file(path) != want:
                path.unlink(missing_ok=True)
        (cache_dir / (name + '.part')).unlink(missing_ok=True)


def stage_release(cache_dir, version=None, source=None, esp_root=None, update_esp=True,
                  write_auto_update=True, include_apple_full=False, include_apple_update=True,
                  apple_mirror=None, releases_url=RELEASES_API, userland_root='', proxies=None,
                  keep_shared=None, esp_free_bytes=None):
    """Stage and SHA-256-verify all required artifacts for an offline Maintenance Linux upgrade into CACHE_DIR,
    and optionally update ESP EFI/UniXNU/Installer/ in place."""
    proxies = macos_system_proxies() if proxies is None else proxies
    cache_dir = Path(cache_dir)
    cache_dir.mkdir(parents=True, exist_ok=True)

    rel = resolve_release(version=version, source=source, releases_url=releases_url, proxies=proxies)
    if rel['local_dir'] is not None:
        sums_text = Path(rel['sums_url']).read_text(encoding='utf-8')
    else:
        sums_text = fetch_bytes(rel['sums_url'], proxies=proxies, timeout=20, allow_mirrors=True).decode('utf-8')
    want = parse_sha256sums(sums_text)
    required_top = ('prebuilt-manifest.json', 'installer.img', *ARCHIVE_NAMES)
    missing = [name for name in required_top if name not in want]
    if missing:
        raise StageError(f'PREBUILT-SHA256SUMS missing entries: {", ".join(missing)}')

    clean_stale_cache(cache_dir, want)

    def asset_url(filename):
        if rel['local_dir'] is not None:
            return rel['local_dir'] / filename
        if 'assets' in rel and filename in rel['assets']:
            return rel['assets'][filename]
        return f"{rel['base_url']}/{filename}"

    log('staging prebuilt-manifest.json and installer.img...')
    download_verified(asset_url('prebuilt-manifest.json'), cache_dir / 'prebuilt-manifest.json',
                      want['prebuilt-manifest.json'], proxies=proxies)
    manifest = json.loads((cache_dir / 'prebuilt-manifest.json').read_text(encoding='utf-8'))
    target_version = manifest.get('version') or rel['version']
    if not target_version:
        raise StageError('cannot determine target release version from prebuilt-manifest.json')
    if esp_root is not None:
        drop_stale_updates(esp_root, target_version)

    inspected_box = {}

    def verify_installer_part(part_path):
        info = inspect_installer_image(part_path)
        embedded_sums = info['prebuilt_sums']
        for name in ('prebuilt-manifest.json', *ARCHIVE_NAMES):
            if embedded_sums.get(name) != want[name]:
                raise StageError(f'installer.img internal prebuilt.sha256 mismatch for {name}')
        inspected_box['info'] = info

    download_verified(asset_url('installer.img'), cache_dir / 'installer.img',
                      want['installer.img'], proxies=proxies, extra_check=verify_installer_part)
    inspected = inspected_box.get('info') or inspect_installer_image(cache_dir / 'installer.img')

    for name in ARCHIVE_NAMES:
        expected_size = None
        for role_info in (manifest.get('archives') or {}).values():
            if role_info.get('filename') == name and 'bytes' in role_info:
                expected_size = int(role_info['bytes'])
        raw_cache_free = esp_free_bytes_for(cache_dir, explicit_free_bytes=esp_free_bytes)
        if raw_cache_free is not None and expected_size is not None and raw_cache_free < expected_size + (16 << 20):
            raise StageError(f'not enough free space on hidden ESP for {name} ({expected_size >> 20} MiB needed)')
        log(f'staging {name}...')
        download_verified(asset_url(name), cache_dir / name, want[name],
                          expected_size=expected_size, proxies=proxies)

    # Atomically write PREBUILT-SHA256SUMS after the top-level release files match it.
    sums_tmp = cache_dir / 'PREBUILT-SHA256SUMS.new'
    sums_tmp.write_text(sums_text, encoding='utf-8')
    os.replace(sums_tmp, cache_dir / 'PREBUILT-SHA256SUMS')

    # Pre-fetch all remote UEFI recipe modules into cache_dir/uefi/<sha256>.
    uefi_rows = read_setup_uefi_rows(cache_dir / 'piano-prebuilt-setup.tar.zst', manifest=manifest)
    unique_uefi = {}
    for row in uefi_rows:
        unique_uefi.setdefault(row[1], row)
    if unique_uefi:
        uefi_dir = cache_dir / 'uefi'
        uefi_dir.mkdir(parents=True, exist_ok=True)
        log(f'staging {len(unique_uefi)} pinned UEFI modules...')

        def fetch_one_uefi(row):
            url, digest_hex, size = row
            try:
                download_verified(url, uefi_dir / digest_hex, digest_hex, expected_size=size, proxies=proxies)
            except StageError as error:
                return row, error

        lost = list(unique_uefi.values())
        for workers in (8, 1):   # one lost connection among some 175 small files must not end the update (W-469)
            with ThreadPoolExecutor(max_workers=workers) as pool:
                failed = [result for result in pool.map(fetch_one_uefi, lost) if result]
            lost = [row for row, _ in failed]
            if not lost:
                break
            log(f'{len(lost)} of {len(unique_uefi)} UEFI modules did not arrive: {failed[-1][1]}')
        if lost:
            raise StageError(f'{len(lost)} of {len(unique_uefi)} UEFI modules did not arrive; what is here stays, try again or use another '
                             f'network or a proxy: {failed[-1][1]}')
        # The folder outlives the update (piano-update.sh, tablet.py): what this recipe does not name goes, or it would only grow.
        for path in uefi_dir.iterdir():
            if path.is_file() and path.name not in unique_uefi:
                path.unlink(missing_ok=True)

    # Pre-fetch Apple CDN KernelCache + TrustCaches (or full Apple image set when --apple is set).
    pins_data = inspected.get('pins')
    if pins_data and (include_apple_full or include_apple_update):
        comps = FULL_APPLE_COMPONENTS if include_apple_full else UPDATE_APPLE_COMPONENTS
        stage_apple_members(pins_data, cache_dir, comps, proxies=proxies, apple_mirror=apple_mirror)

    # Update ESP EFI/UniXNU/Installer/<ver>-<sha8>/ directly in place so bootflag=11 boots the new installer!
    esp_dir = None
    auto_intent = None
    if write_auto_update:
        auto_intent = {
            'mode': 'update',
            'version': target_version,
            'manifest_sha256': want['prebuilt-manifest.json'],
            'source': 'macos-stage',
        }
        if keep_shared is not None:
            auto_intent['keep_shared'] = bool(keep_shared)
        else:
            sh_pol = inspect_macos_shared_volume(userland_root=userland_root)
            if sh_pol['present']:
                auto_intent['keep_shared'] = bool(sh_pol['default_keep'])
    if update_esp:
        esp_dir = apply_esp_update_macos(target_version, inspected, esp_root=esp_root,
                                         userland_root=userland_root, auto_update=auto_intent,
                                         esp_free_bytes=esp_free_bytes)
        if esp_dir:
            log(f'updated ESP maintenance environment -> {esp_dir}')

    ready_meta = {
        'version': target_version,
        'staged_at': int(time.time()),
        'uefi_modules': len(unique_uefi),
        'apple_full': bool(include_apple_full),
        'apple_update': bool(include_apple_update and pins_data),
        'esp_installer': esp_dir,
    }
    ready_tmp = cache_dir / 'CACHE-READY.new'
    ready_tmp.write_text(json.dumps(ready_meta, indent=2, sort_keys=True) + '\n', encoding='utf-8')
    os.replace(ready_tmp, cache_dir / 'CACHE-READY')
    log(f'staged v{target_version} ready in {cache_dir} (100% SHA-256 verified)')
    return ready_meta


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--cache-dir', type=Path,
                   help='destination cache directory (default: hidden ESP EFI/UniXNU/Cache mounted -o nobrowse)')
    p.add_argument('--version', help='specific release version or tag (e.g. v1.2.0); default: latest GitHub release')
    p.add_argument('--from', dest='source', help='local release directory or release base URL')
    p.add_argument('--releases-url', default=os.environ.get('PIANO_RELEASES_API', RELEASES_API))
    p.add_argument('--esp-root', type=Path, help='mounted ESP directory to update EFI/UniXNU/Installer in place')
    p.add_argument('--no-esp', action='store_true', help='skip updating ESP EFI/UniXNU/Installer in place')
    p.add_argument('--no-auto-update', action='store_true',
                   help='do not write one-shot EFI/UniXNU/Installer/work/auto-update.json on ESP')
    p.add_argument('--apple', action='store_true', help='also pre-download full ~13.5 GB Apple AEA system images + FCS keys')
    p.add_argument('--no-apple-kernel', action='store_true', help='skip pre-downloading Apple KernelCache + TrustCaches')
    p.add_argument('--apple-mirror', type=Path, help='local Apple member directory (for offline staging or testing)')
    sh_group = p.add_mutually_exclusive_group()
    sh_group.add_argument('--keep-shared', dest='keep_shared', action='store_const', const=True, default=None,
                          help='preserve any existing Shared partition during upgrade')
    sh_group.add_argument('--merge-shared', dest='keep_shared', action='store_const', const=False,
                          help='delete and merge an adjacent Shared partition into OS storage during upgrade')
    p.add_argument('--relabel-esp', nargs=2, metavar=('DEVICE', 'LABEL'),
                   help=argparse.SUPPRESS)
    args = p.parse_args(argv)

    if args.relabel_esp:
        relabel_fat32_volume(args.relabel_esp[0], args.relabel_esp[1])
        return

    userland_root = os.environ.get('PIANO_USERLAND_ROOT', '')

    try:
        if args.cache_dir is not None:
            stage_release(
                cache_dir=args.cache_dir,
                version=args.version,
                source=args.source,
                esp_root=args.esp_root,
                update_esp=not args.no_esp,
                write_auto_update=not args.no_auto_update,
                include_apple_full=args.apple,
                include_apple_update=not args.no_apple_kernel,
                apple_mirror=args.apple_mirror,
                releases_url=args.releases_url,
                userland_root=userland_root,
                keep_shared=args.keep_shared,
            )
        else:
            if args.apple:
                raise StageError('full 13.5 GB --apple staging exceeds the 2 GiB hidden ESP; pass --cache-dir <USB_PATH>')
            with open_hidden_esp(esp_root=args.esp_root, userland_root=userland_root) as hidden_esp:
                if hidden_esp is not None:
                    stage_release(
                        cache_dir=hidden_esp / ESP_CACHE_REL,
                        version=args.version,
                        source=args.source,
                        esp_root=hidden_esp,
                        update_esp=not args.no_esp,
                        write_auto_update=not args.no_auto_update,
                        include_apple_full=False,
                        include_apple_update=not args.no_apple_kernel,
                        apple_mirror=args.apple_mirror,
                        releases_url=args.releases_url,
                        userland_root=userland_root,
                        keep_shared=args.keep_shared,
                    )
                else:
                    fallback_cache = Path(f'{userland_root}/Volumes/Shared/piano-cache')
                    stage_release(
                        cache_dir=fallback_cache,
                        version=args.version,
                        source=args.source,
                        esp_root=args.esp_root,
                        update_esp=not args.no_esp,
                        write_auto_update=not args.no_auto_update,
                        include_apple_full=False,
                        include_apple_update=not args.no_apple_kernel,
                        apple_mirror=args.apple_mirror,
                        releases_url=args.releases_url,
                        userland_root=userland_root,
                        keep_shared=args.keep_shared,
                    )
    except (StageError, OSError, ValueError) as err:
        sys.exit(f'piano-update: {err}')


if __name__ == '__main__':
    main()
