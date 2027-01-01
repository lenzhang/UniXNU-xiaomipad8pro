# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build-support/tablet.py (the download half).
# Changed: the pins are this repository's, a file copied onto itself is only checked, and the parts of the
# assembly that are not transfers are elsewhere.
"""The transfers of an installation on the tablet: a release's files over several connections, Apple's members through fetch-inputs.py.
Every one of them goes on where an earlier attempt or a lost connection stopped, is checked against its pinned SHA-256 and only then
gets its name. The HTTP proxy of the session (network.Network.use_proxy) and the system's certificates hold for all of them."""
import contextlib
import errno
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import threading
import urllib.error
import urllib.request
import zlib

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tooling/linux-build'))
import apple_aea  # noqa: E402

MIB = 1 << 20
READ = 256 << 10
CONNECTIONS, PIECE = 8, 4 * MIB   # of a release's file: in some networks each connection to GitHub is slow, and only that (#681)
PREBUILT = 50 * MIB   # preflight estimate only, when a release has no archive sizes
# The members an assembly takes, in the order they are fetched; the first is the macOS system image.
ASSEMBLY = ('OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS', 'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache',
            'KernelCache')
GITHUB_PREFIXES = ('https://github.com/', 'https://raw.githubusercontent.com/')
GITHUB_MIRRORS = ('https://ghfast.top', 'https://gh-proxy.com', 'https://ghproxy.net')
# jsDelivr has the files of a public repository at a commit; a branch it may serve days old. Asked after the mirrors above (W-469).
COMMIT_MIRRORS = ('https://fastly.jsdelivr.net', 'https://gcore.jsdelivr.net', 'https://cdn.jsdelivr.net')
PROXY_ENVS = ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY')
PROBE_TIMEOUT, PROBE_TRIES = 15, 2
DIRECT_PROBE_TIMEOUT, DIRECT_PROBE_TRIES = 5, 1
USB_SYSFS = Path('/sys/class/block')
USB_DEV = Path('/dev')
PARTLABEL_DIR = Path('/dev/disk/by-partlabel')
PROC_MOUNTS = Path('/proc/mounts')
HOST_CACHE_DIR = Path('/run/piano/cache')
HOST_CACHE_DONE = Path('/run/piano/host-cache-done')
SHARED_MOUNT_DIR = Path('/run/setup-shared')
ESP_MOUNT_DIR = Path('/run/setup-esp')
SHARED_CACHE_SUBDIR = 'piano-cache'
ESP_CACHE_SUBDIR = 'EFI/UniXNU/Cache'
FAST_VERIFY_MAX = 128 * MIB
INSTALLER_ENV_META = Path('/etc/piano-installer.json')
BUILT_IN_SUMS = Path('/opt/piano/prebuilt.sha256')
RAW = '.deflate'   # added to an Apple member's name: its raw piece of the IPSW, as install.sh and install.cmd fetch it (W-476)


def _fetch_inputs():
    return runpy.run_path(str(REPO / 'tooling/installer/fetch-inputs.py'))


def preflight():
    """Load what opens Apple's archives: an environment without it stops at the check, not after 13 GiB. apple_aea.py loads it late."""
    _fetch_inputs()
    from cryptography.hazmat.primitives.asymmetric import ec  # noqa: F401
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM  # noqa: F401


class Progress:
    """Bytes done of a step's total, reported through CALLBACK(step, done, total). Where that returns False, a download ends."""

    def __init__(self, callback, step, total, unknown_archives=False):
        self.callback, self.step, self.total, self.done = callback or (lambda *a: None), step, total, 0
        self.unknown_archives = unknown_archives
        self.add(0)

    def add(self, count):
        self.done += count
        if self.unknown_archives:
            return self.callback(self.step, self.done, None)
        return self.callback(self.step, min(self.done, self.total), self.total)


def _have(path, size, sha256, keep=False):
    """PATH holds SIZE bytes (None: any) of SHA256; a file that does not is removed. KEEP: not one that has its size."""
    path = Path(path)
    if not path.is_file():
        return False
    sized = size is None or path.stat().st_size == size
    if sized and (digest(path) if keep else found(path, sha256)) == sha256:
        return True
    if not (keep and sized):
        path.unlink()
    return False


def digest(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def found(path, sha256):
    """The digest of PATH. Before a file goes because it is not SHA256, what the storage has is read: the first bytes may have been wrong in
    memory only."""
    first = digest(path)
    if sha256 in (None, first):
        return first
    with open(path, 'rb') as stream:
        with contextlib.suppress(OSError):   # Windows flushes only what is open for writing
            os.fsync(stream.fileno())
        apple_aea.forget_pages(stream.fileno())
    return digest(path)


def get(url, destination, progress, sha256=None):
    """URL (or a local path) into DESTINATION, checked against SHA256."""
    if re.match(r'https?://', str(url)):
        def check(part):
            _check(url, part, sha256)
        check.verified = bool(sha256)
        check.sha256 = sha256
        return download(url, destination, progress, check)
    if _same(url, destination):
        if sha256 and (actual := found(url, sha256)) != sha256:   # the only copy: it stays
            raise ValueError(f'{url}: SHA-256 {actual}, expected {sha256}')
        if progress.add(os.path.getsize(url)) is False:
            raise InterruptedError('download interrupted')
        return destination
    with open(url, 'rb') as stream, open(destination, 'wb') as out:
        while block := stream.read(READ):
            out.write(block)
            if progress.add(len(block)) is False:
                Path(destination).unlink(missing_ok=True)
                raise InterruptedError('download interrupted')
    _check(url, destination, sha256)
    return destination


def _same(source, destination):
    """Whether both are one file, whatever the paths say: a folder reached through a link has two names."""
    return os.path.exists(source) and os.path.exists(destination) and os.path.samefile(source, destination)


def _check(url, path, sha256):
    if sha256 and (actual := found(path, sha256)) != sha256:
        Path(path).unlink()
        raise ValueError(f'{url}: SHA-256 {actual}, expected {sha256}')


def _has_proxy():
    return any(os.environ.get(name, '').strip() for name in PROXY_ENVS)


_STICKY_LOCK = threading.Lock()
_STICKY_MIRRORS = {}   # {(github_prefix, proxy_signature): mirror_prefix}


def reset_sticky_mirrors():
    with _STICKY_LOCK:
        _STICKY_MIRRORS.clear()


def _proxy_signature():
    return tuple(os.environ.get(name, '').strip() for name in PROXY_ENVS)


def _github_prefix(text):
    return next((prefix for prefix in GITHUB_PREFIXES if text.startswith(prefix)), None)


def _sticky_mirror_for(prefix):
    if not prefix:
        return None
    with _STICKY_LOCK:
        return _STICKY_MIRRORS.get((prefix, _proxy_signature()))


def _remember_sticky_mirror(prefix, mirror_prefix):
    if not prefix:
        return
    key = (prefix, _proxy_signature())
    with _STICKY_LOCK:
        if mirror_prefix:
            _STICKY_MIRRORS[key] = mirror_prefix
        else:
            _STICKY_MIRRORS.pop(key, None)


def _mirrored(url):
    """{mirror: its address of URL}, in the order they are asked."""
    addresses = {prefix.rstrip('/'): f'{prefix.rstrip("/")}/{url}' for prefix in GITHUB_MIRRORS}
    if pinned := re.fullmatch(r'https://raw[.]githubusercontent[.]com/([^/]+/[^/]+)/([0-9a-f]{40})/([^?]+)', url):
        addresses |= {prefix: f'{prefix}/gh/{pinned[1]}@{pinned[2]}/{pinned[3]}' for prefix in COMMIT_MIRRORS}
    return addresses


def _candidate_mirror_prefix(candidate, original_url):
    return next((mirror for mirror, address in _mirrored(original_url).items() if address == candidate), None)


def mirror_urls(url, allow_mirrors=False):
    """Candidate URLs for URL: origin first (via session proxy if configured), followed by built-in domestic GitHub
    accelerator mirrors (connected directly, bypassing any broken proxy) ONLY when the caller enforces cryptographic
    SHA-256 / self-image verification on the downloaded payload. Once direct origin fails and a mirror passes SHA-256
    in this process, that mirror becomes sticky first choice for subsequent verified fetches of the same GitHub host."""
    text = str(url)
    origin_prefix = _github_prefix(text)
    if not allow_mirrors or not origin_prefix:
        return [text]
    preferred = _sticky_mirror_for(origin_prefix)
    mirrors = _mirrored(text)
    if preferred in mirrors:
        return [mirrors.pop(preferred), *mirrors.values(), text]
    return [text, *mirrors.values()]


def _usb_enabled():
    return USB_SYSFS != Path('/sys/class/block') or (os.geteuid() == 0 and INSTALLER_ENV_META.is_file())


def _internal_mounts_enabled():
    return PARTLABEL_DIR != Path('/dev/disk/by-partlabel') or (os.geteuid() == 0 and INSTALLER_ENV_META.is_file())


def _device_mounted(dev):
    """True when DEV (or its resolved block node) already appears in /proc/mounts."""
    if not PROC_MOUNTS.is_file():
        return False
    targets = {str(dev)}
    try:
        targets.add(str(Path(dev).resolve()))
    except OSError:
        pass
    try:
        lines = PROC_MOUNTS.read_text(errors='ignore').splitlines()
    except OSError:
        return False
    for line in lines:
        parts = line.split()
        if not parts:
            continue
        src = parts[0]
        if src in targets:
            return True
        if src.startswith('/dev/'):
            try:
                if str(Path(src).resolve()) in targets:
                    return True
            except OSError:
                continue
    return False


def _internal_disks():
    """Base sdX names belonging to internal UFS storage so USB scan never touches internal LUNs."""
    names = set()
    for raw in (os.environ.get('DISK'), '/dev/disk/internal', '/dev/disk/by-partlabel/super'):
        if not raw:
            continue
        try:
            resolved = Path(raw).resolve().name
        except OSError:
            continue
        if re.fullmatch(r'sd[a-z]+\d*', resolved):
            names.add(re.sub(r'\d+$', '', resolved))
    return names


def _usb_partitions():
    """Candidate external USB block device nodes (/dev/sdX1 or superfloppy /dev/sdX), excluding internal UFS."""
    if not _usb_enabled() or not USB_SYSFS.is_dir():
        return []
    internal = _internal_disks()
    entries = sorted((p for p in USB_SYSFS.iterdir() if re.fullmatch(r'sd[a-z]+\d*', p.name)), key=lambda p: p.name)
    by_name = {p.name: p for p in entries}
    candidates = []
    for entry in entries:
        base = re.sub(r'\d+$', '', entry.name)
        if base in internal:
            continue
        try:
            real = str(entry.resolve())
        except OSError:
            real = str(entry)
        if 'ufshc' in real.lower():
            continue
        if '/devices/' in real and '/usb' not in real.lower():
            continue
        # Skip whole-disk sdX when child partition nodes sdX1.. exist in sysfs or inside sdX/.
        if entry.name == base and (any(n != base and n.startswith(base) and n[len(base):].isdigit() for n in by_name) or
                                   any(p.is_dir() and p.name.startswith(base) and p.name[len(base):].isdigit()
                                       for p in entry.iterdir() if p.exists())):
            continue
        size_file = entry / 'size'
        if size_file.is_file():
            try:
                if int(size_file.read_text().strip()) <= 0:
                    continue
            except ValueError:
                continue
        dev = USB_DEV / entry.name
        if dev.exists():
            candidates.append(dev)
    return candidates


def _mount_ro_fs(dev, mount_dir, fs_types=()):
    cmds = [['mount', '-t', fs, '-o', 'ro', str(dev), str(mount_dir)] for fs in fs_types]
    if not fs_types:
        cmds = [['mount', '-o', 'ro', str(dev), str(mount_dir)],
                ['mount', '-t', 'ext4', '-o', 'ro,noload', str(dev), str(mount_dir)]]
    for cmd in cmds:
        done = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)
        if done.returncode == 0:
            return True
    return False


def _mount_usb_ro(dev, mount_dir):
    return _mount_ro_fs(dev, mount_dir)


def _umount_usb(mount_dir):
    subprocess.run(['umount', str(mount_dir)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)


def _expand_cache_folders(base, include_subdirs=True):
    """Candidate cache folders inside a mounted root or cache directory."""
    seen = set()
    out = []

    def add(path):
        if path in seen:
            return
        try:
            if path.is_dir():
                seen.add(path)
                out.append(path)
        except OSError:
            pass

    add(base)
    add(base / 'cache')
    add(base / SHARED_CACHE_SUBDIR)
    if include_subdirs:
        try:
            subdirs = [p for p in sorted(base.iterdir()) if p.is_dir() and not p.name.startswith('.')]
        except OSError:
            subdirs = []
        for sub in subdirs:
            if sub.name in ('uefi', 'apple', 'keys'):
                continue
            add(sub)
            add(sub / 'cache')
            add(sub / SHARED_CACHE_SUBDIR)
    return out


def _iter_cache_folders(include_internal=True, include_usb=True):
    """Yield local read-only cache folders in priority order:
    1) /run/piano/cache (RAM cache pushed over USB by install.sh / install.cmd)
    2) Hidden ESP partition EFI/UniXNU/Cache/ (staged privately with -o nobrowse by piano-update in macOS before reboot)
    3) Legacy Shared partition piano-cache/
    4) Attached external USB partitions (mounted read-only and unmounted immediately in finally)."""
    if HOST_CACHE_DIR.is_dir():
        for folder in _expand_cache_folders(HOST_CACHE_DIR):
            yield folder

    parent_tmp = Path('/run/piano') if Path('/run/piano').is_dir() else None

    if include_internal:
        esp_live = ESP_MOUNT_DIR / ESP_CACHE_SUBDIR
        if esp_live.is_dir():
            for folder in _expand_cache_folders(esp_live):
                yield folder
        elif _internal_mounts_enabled():
            esp_dev = PARTLABEL_DIR / 'esp'
            if esp_dev.exists() and not _device_mounted(esp_dev):
                mount_dir = Path(tempfile.mkdtemp(prefix='esp-cache-', dir=parent_tmp))
                mounted = False
                try:
                    mounted = _mount_ro_fs(esp_dev, mount_dir, ('vfat',))
                    if mounted and (mount_dir / ESP_CACHE_SUBDIR).is_dir():
                        for folder in _expand_cache_folders(mount_dir / ESP_CACHE_SUBDIR):
                            yield folder
                finally:
                    if mounted:
                        _umount_usb(mount_dir)
                    try:
                        mount_dir.rmdir()
                    except OSError:
                        pass

        shared_live = SHARED_MOUNT_DIR / SHARED_CACHE_SUBDIR
        if shared_live.is_dir():
            for folder in _expand_cache_folders(shared_live):
                yield folder
        elif _internal_mounts_enabled():
            shared_dev = PARTLABEL_DIR / 'shared_data'
            if shared_dev.exists() and not _device_mounted(shared_dev):
                mount_dir = Path(tempfile.mkdtemp(prefix='shared-cache-', dir=parent_tmp))
                mounted = False
                try:
                    mounted = _mount_ro_fs(shared_dev, mount_dir, ('hfsplus', 'exfat', 'vfat'))
                    if mounted and (mount_dir / SHARED_CACHE_SUBDIR).is_dir():
                        for folder in _expand_cache_folders(mount_dir / SHARED_CACHE_SUBDIR):
                            yield folder
                finally:
                    if mounted:
                        _umount_usb(mount_dir)
                    try:
                        mount_dir.rmdir()
                    except OSError:
                        pass

    if include_usb:
        for dev in _usb_partitions():
            mount_dir = Path(tempfile.mkdtemp(prefix='usb-cache-', dir=parent_tmp))
            mounted = False
            try:
                mounted = _mount_usb_ro(dev, mount_dir)
                if not mounted:
                    continue
                for folder in _expand_cache_folders(mount_dir):
                    yield folder
            finally:
                if mounted:
                    _umount_usb(mount_dir)
                try:
                    mount_dir.rmdir()
                except OSError:
                    pass


def host_cache_present(cache_dir=None):
    """True when the host USB launcher imported verified release assets into /run/piano/cache."""
    root = Path(cache_dir) if cache_dir is not None else HOST_CACHE_DIR
    if not root.is_dir():
        return False
    if (root / 'CACHE-READY').is_file() or (root / 'PREBUILT-SHA256SUMS').is_file():
        return True
    try:
        return any(p.is_file() for p in root.iterdir())
    except OSError:
        return False


def local_cached_file(filename, destination, progress, check, include_internal=True, include_usb=True):
    """Look for pre-downloaded FILENAME (or content-addressed uefi/<sha256>) in /run/piano/cache, Shared piano-cache/,
    ESP EFI/UniXNU/Cache/, or attached read-only USB partitions matching CHECK / expected SHA-256 before downloading
    over Wi-Fi. Returns Path(destination) on a verified hit, or None."""
    if not filename or not getattr(check, 'verified', False):
        return None
    sha256 = getattr(check, 'sha256', None)
    if not sha256 and BUILT_IN_SUMS.is_file():
        try:
            sha256 = parse_sha256sums(BUILT_IN_SUMS.read_text()).get(filename)
        except OSError:
            sha256 = None
    destination = Path(destination)
    usb_part = destination.with_name(destination.name + '.usb.part')
    part = destination.with_name(destination.name + '.part')
    for folder in _iter_cache_folders(include_internal=include_internal, include_usb=include_usb):
        candidates = [folder / filename]
        if sha256:
            uefi_candidate = folder / 'uefi' / sha256
            if uefi_candidate != candidates[0]:
                candidates.append(uefi_candidate)
        for candidate in candidates:
            try:
                if not candidate.is_file():
                    continue
            except OSError:
                continue
            if candidate.name == filename:
                for sums_name in ('PREBUILT-SHA256SUMS', 'CACHE-SHA256SUMS'):
                    sums_path = folder / sums_name
                    if sha256 and sums_path.is_file():
                        try:
                            listed = parse_sha256sums(sums_path.read_text(errors='ignore')).get(filename)
                        except OSError:
                            listed = None
                        if listed and listed != sha256:
                            candidate = None
                            break
                if candidate is None:
                    continue
            try:
                if sha256 and digest(candidate) != sha256:
                    continue
                copied = 0
                try:
                    with open(candidate, 'rb') as stream, open(usb_part, 'wb') as out:
                        while block := stream.read(READ):
                            out.write(block)
                            copied += len(block)
                            if progress.add(len(block)) is False:
                                raise InterruptedError('download interrupted')
                    check(usb_part)
                except InterruptedError:
                    usb_part.unlink(missing_ok=True)
                    raise
                except (OSError, ValueError, RuntimeError):
                    usb_part.unlink(missing_ok=True)
                    if copied:
                        progress.add(-copied)
                    continue
                os.replace(usb_part, destination)
                part.unlink(missing_ok=True)
                return destination
            except OSError:
                usb_part.unlink(missing_ok=True)
                continue
    return None


def usb_cached_file(filename, destination, progress, check):
    return local_cached_file(filename, destination, progress, check)


def _apple_member_candidates(folder, build, filename):
    out = []
    if build:
        out.append(folder / 'apple' / build / filename)
        out.append(folder / build / filename)
    out.append(folder / filename)
    return out


def _apple_member_files(folder, build, member):
    """(path, raw) of the files in FOLDER that may be MEMBER: the file itself, else (RAW) its raw piece of the IPSW, for the small ones."""
    paths = _apple_member_candidates(folder, build, member['file'])
    yield from ((path, False) for path in paths)
    if member['bytes'] <= FAST_VERIFY_MAX and not member['file'].endswith('.aea'):
        yield from ((path.with_name(path.name + RAW), True) for path in paths)


def _member_blocks(path, raw, size):
    """The content of a cached member. A RAW piece is inflated, never to more than a byte over SIZE, whatever the file holds."""
    with open(path, 'rb') as stream:
        if not raw:
            while block := stream.read(READ):
                yield block
            return
        engine, left = zlib.decompressobj(-15), size + 1
        try:
            while left and not engine.eof and (block := engine.unconsumed_tail or stream.read(READ)):
                data = engine.decompress(block, min(left, READ))
                left -= len(data)
                yield data
            if left and not engine.eof:
                yield engine.flush()   # at most the rest of one match
        except zlib.error as error:
            raise ValueError(f'{path.name}: {error}') from error


def _fcs_key_candidates(folder, build, key_name):
    out = []
    if build:
        out.append(folder / 'apple' / build / 'keys' / key_name)
        out.append(folder / build / 'keys' / key_name)
    out.append(folder / 'keys' / key_name)
    out.append(folder / key_name)
    return out


def cached_apple_member(build, member, destination, progress, include_internal=True, include_usb=True):
    """Copy and SHA-256-verify an Apple IPSW member from local cache (/run/piano/cache, Shared, ESP, or USB) in a single
    streaming pass; its raw piece of the IPSW is inflated on the way. Corrupt or truncated cache files are skipped cleanly so
    download_member falls back to network."""
    destination = Path(destination)
    expected_bytes = member['bytes']
    expected_sha = member['sha256']
    expected_progress = member.get('compressed', expected_bytes)
    cache_part = destination.with_name(destination.name + '.cache.part')
    for folder in _iter_cache_folders(include_internal=include_internal, include_usb=include_usb):
        for candidate, raw in _apple_member_files(folder, build, member):
            try:
                if not candidate.is_file() or not raw and candidate.stat().st_size != expected_bytes:
                    continue
            except OSError:
                continue
            copied = 0
            reported = 0
            hasher = hashlib.sha256()
            try:
                with open(cache_part, 'wb') as out:
                    for block in _member_blocks(candidate, raw, expected_bytes):
                        out.write(block)
                        hasher.update(block)
                        copied += len(block)
                        target = copied * expected_progress // expected_bytes if expected_bytes else 0
                        delta = max(0, target - reported)
                        if progress.add(delta) is False:
                            raise InterruptedError('download interrupted')
                        reported += delta
                if copied != expected_bytes or hasher.hexdigest() != expected_sha:
                    raise ValueError('cached Apple member SHA-256 mismatch')
                if reported < expected_progress:
                    if progress.add(expected_progress - reported) is False:
                        raise InterruptedError('download interrupted')
                    reported = expected_progress
            except InterruptedError:
                cache_part.unlink(missing_ok=True)
                raise
            except (OSError, ValueError):
                cache_part.unlink(missing_ok=True)
                if reported:
                    progress.add(-reported)
                continue
            os.replace(cache_part, destination)
            return destination
    return None


def cached_fcs_key(member, values, build=None, include_internal=True, include_usb=True):
    """Unwrap an AEA archive key using a pre-fetched WKMS .fcs.pem key from local cache, or return None on miss/bad key."""
    key_name = member['file'] + '.fcs.pem'
    build = build or member.get('source')
    for folder in _iter_cache_folders(include_internal=include_internal, include_usb=include_usb):
        for candidate in _fcs_key_candidates(folder, build, key_name):
            try:
                if not candidate.is_file():
                    continue
                size = candidate.stat().st_size
                if size <= 0 or size > (1 << 16):
                    continue
                pem = candidate.read_bytes()
                return apple_aea.archive_key(values, pem)
            except (OSError, ValueError, KeyError):
                continue
    return None


def find_cached_file(filename, sha256=None, size=None, include_internal=True):
    """Return a verified cached file bytes/presence check (True/False) for pre-transaction offline detection."""
    if not filename:
        return False
    if not sha256 and BUILT_IN_SUMS.is_file():
        try:
            sha256 = parse_sha256sums(BUILT_IN_SUMS.read_text()).get(filename)
        except OSError:
            sha256 = None
    for folder in _iter_cache_folders(include_internal=include_internal, include_usb=True):
        candidates = [folder / filename]
        if sha256:
            uefi_path = folder / 'uefi' / sha256
            if uefi_path != candidates[0]:
                candidates.append(uefi_path)
        for candidate in candidates:
            try:
                if not candidate.is_file():
                    continue
                st = candidate.stat()
                if size is not None and st.st_size != size:
                    continue
                if sha256:
                    if digest(candidate) != sha256:
                        continue
                elif st.st_size <= 0:
                    continue
                return True
            except OSError:
                continue
    return False


def read_cached_bytes(filename, sha256, include_internal=True):
    """Read a verified small file (e.g. piano-prebuilt-setup.tar.zst) from local cache without modifying target disks."""
    for folder in _iter_cache_folders(include_internal=include_internal, include_usb=True):
        for candidate in (folder / filename, *( [folder / 'uefi' / sha256] if sha256 else [] )):
            try:
                if not candidate.is_file():
                    continue
                data = candidate.read_bytes()
                if hashlib.sha256(data).hexdigest() == sha256:
                    return data
            except OSError:
                continue
    return None


def has_cached_apple_member(build, member, require_key=False, include_internal=True):
    """Fast pre-transaction check whether MEMBER (and its FCS key when REQUIRE_KEY) is present and valid in local cache.
    Files <= FAST_VERIFY_MAX are hashed in full immediately; multi-GiB AEA archives check exact size + valid sidecar or
    authenticated AEA header + HPKE key unwrap (full-file SHA-256 is still enforced during the actual copy/decrypt)."""
    expected_bytes = member['bytes']
    expected_sha = member['sha256']
    for folder in _iter_cache_folders(include_internal=include_internal, include_usb=True):
        for candidate, raw in _apple_member_files(folder, build, member):
            try:
                if not candidate.is_file() or not raw and candidate.stat().st_size != expected_bytes:
                    continue
                if raw:
                    hasher = hashlib.sha256()
                    for block in _member_blocks(candidate, raw, expected_bytes):
                        hasher.update(block)
                    if hasher.hexdigest() != expected_sha:
                        continue
                    return True
                if expected_bytes <= FAST_VERIFY_MAX:
                    if digest(candidate) != expected_sha:
                        continue
                else:
                    sidecar = candidate.with_name(candidate.name + '.sha256')
                    if sidecar.is_file():
                        try:
                            meta = json.loads(sidecar.read_text())
                            if meta.get('sha256') and meta.get('sha256') != expected_sha:
                                continue
                            if meta.get('bytes') and meta.get('bytes') != expected_bytes:
                                continue
                        except ValueError:
                            pass
                    if member['file'].endswith('.aea'):
                        _, _, values = apple_aea.metadata(candidate)
                        if require_key and cached_fcs_key(member, values, build=build, include_internal=include_internal) is None:
                            continue
                if require_key and member['file'].endswith('.aea') and expected_bytes <= FAST_VERIFY_MAX:
                    _, _, values = apple_aea.metadata(candidate)
                    if cached_fcs_key(member, values, build=build, include_internal=include_internal) is None:
                        continue
                return True
            except (OSError, ValueError, KeyError):
                continue
    return False


class Piece(threading.Thread):
    """URL's bytes from START, over a connection of its own. What a lost connection brought is kept."""

    def __init__(self, url, start, fast_probe=False, bypass_proxy=False):
        super().__init__(daemon=True)
        self.url, self.first = str(url), start
        self.fast_probe = fast_probe
        self.bypass_proxy = bypass_proxy
        self.stopped = False
        self.data, self.error = bytearray(), None
        self.end = self.size = None   # of this piece and of the file, once the server has answered
        self.start()

    def take(self, timeout=120):
        if self.stopped:
            return
        at = self.first + len(self.data)
        request = urllib.request.Request(self.url, headers={'Range': f'bytes={at}-{self.first + PIECE - 1}'})
        open_url = (urllib.request.build_opener(urllib.request.ProxyHandler({})).open
                    if self.bypass_proxy else urllib.request.urlopen)
        try:
            stream = open_url(request, timeout=timeout)
        except urllib.error.HTTPError as error:
            if error.code != 416:
                raise
            self.end = self.size = at   # nothing after what is here
            return
        with stream:
            if stream.status == 206:
                self.size = int(stream.headers['Content-Range'].rpartition('/')[2])
                self.end = min(self.size, self.first + PIECE)
                skip = 0
            else:   # a server without ranges sends the whole file
                self.end = self.size = stream.length
                skip = at
            while block := stream.read1(min(skip, READ) or READ):
                if self.stopped:
                    return
                if skip:
                    skip -= len(block)
                else:
                    self.data += block
        if self.end is not None and self.first + len(self.data) < self.end:
            raise ConnectionError(f'the connection closed after {self.first + len(self.data)} of {self.size} bytes')

    def run(self):
        if self.fast_probe and not self.data:
            has_proxy = _has_proxy()
            tries = PROBE_TRIES if has_proxy else DIRECT_PROBE_TRIES
            timeout = PROBE_TIMEOUT if has_proxy else DIRECT_PROBE_TIMEOUT
            for attempt in range(tries):
                try:
                    self.take(timeout=timeout)
                    break
                except OSError as error:
                    if isinstance(error, urllib.error.HTTPError) and error.code not in (408, 429, 500, 502, 503, 504):
                        self.error = error
                        return
                    if len(self.data) > 0:
                        break
                    if attempt + 1 >= tries:
                        self.error = error
                        return
                    apple_aea.time.sleep(min(attempt + 1, 2))
            if self.end is not None and self.first + len(self.data) >= self.end:
                return
        while True:
            before = len(self.data)
            try:
                return apple_aea.persistent(self.take)
            except OSError as error:
                if isinstance(error, urllib.error.HTTPError) or len(self.data) <= before:
                    self.error = error
                    return


def _download_stream(candidate, destination, part, progress, told, fast_probe, bypass_proxy=False):
    """Stream CANDIDATE into PART from PART's current byte length, advancing PROGRESS monotonically beyond TOLD."""
    done = part.stat().st_size if part.is_file() else 0   # DONE: what the part holds
    pieces = [Piece(candidate, done, fast_probe=fast_probe, bypass_proxy=bypass_proxy)]
    try:
        with open(part, 'ab', buffering=0) as out:
            while pieces:
                first = pieces[0]
                first.join(1)
                waiting = first.is_alive()
                data = bytes(first.data[done - first.first:])
                try:
                    if out.write(data) != len(data):
                        raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
                except OSError as error:
                    raise RuntimeError(f'{destination.name}: {error}') from error   # asking again would not help
                done += len(data)
                arrived = done + sum(len(piece.data) for piece in pieces[1:])
                step_delta = max(0, arrived - told)
                if progress.add(step_delta) is False:   # called also without news: the session ends after a while without a sign
                    raise InterruptedError('download interrupted')
                told = max(told, arrived)
                while (last := pieces[-1]).end is not None and last.end < last.size and len(pieces) < CONNECTIONS:
                    pieces.append(Piece(candidate, last.end, fast_probe=False, bypass_proxy=bypass_proxy))
                if waiting:
                    continue
                if error := first.error:
                    raise OSError(f'{destination.name}: the download keeps failing ({error}); check the network and try again, it '
                                  f'goes on after {done / MIB:.0f} MiB') from error
                pieces.pop(0)
        return told
    finally:
        for piece in pieces:
            piece.stopped = True   # memory only; the caller owns the file


def download(url, destination, progress, check):
    """URL into DESTINATION once CHECK(file) raises nothing. It arrives in DESTINATION.part, in order, which a failed attempt or a
    reset leaves for the next request to take up. A part that was taken up and fails CHECK is another file's: it is fetched
    once more, whole. When zero-proxy GitHub connections fail and CHECK verifies SHA-256, public mirror prefixes are tried."""
    destination = Path(destination)
    filename = Path(str(url).split('?', 1)[0]).name
    hit = local_cached_file(filename, destination, progress, check)
    if hit is not None:
        return hit
    part = destination.with_name(destination.name + '.part')
    url_text = str(url)
    origin_prefix = _github_prefix(url_text)
    allow_mirrors = bool(getattr(check, 'verified', False))
    candidates = mirror_urls(url_text, allow_mirrors=allow_mirrors)
    had_initial_part = part.is_file() and part.stat().st_size > 0
    told = 0
    last_error = None
    index = 0
    while index < len(candidates):
        candidate = candidates[index]
        mirror_prefix = _candidate_mirror_prefix(candidate, url_text)
        is_mirror = mirror_prefix is not None
        has_fallback = index + 1 < len(candidates)
        try:
            told = _download_stream(candidate, destination, part, progress, told, fast_probe=has_fallback,
                                    bypass_proxy=(is_mirror and _has_proxy()))
        except InterruptedError:
            raise
        except OSError as error:
            last_error = error
            cause = error.__cause__
            if not is_mirror and isinstance(cause, urllib.error.HTTPError) and cause.code == 404:
                raise
            index += 1
            continue
        try:
            check(part)
        except (ValueError, RuntimeError) as error:
            part.unlink(missing_ok=True)
            progress.add(-told)
            told = 0
            if had_initial_part:
                had_initial_part = False
                continue   # retry the same candidate once from byte 0
            if getattr(error, 'fatal_download', False):
                raise
            last_error = error
            index += 1
            continue
        if allow_mirrors and origin_prefix:   # a mirror answers only after GitHub, or the mirror remembered before, did not
            _remember_sticky_mirror(origin_prefix, mirror_prefix)
        os.replace(part, destination)
        return destination
    raise last_error


def parse_sha256sums(text):
    """Parse a SHA256SUMS file (64 hex digits, two spaces or space+*, filename) into {name: sha256}."""
    want = {}
    for line in text.splitlines():
        match = re.fullmatch(r'([0-9a-f]{64}) [ *](\S+)', line.strip())
        if match:
            want[match[2]] = match[1]
    return want


def prebuilt(source, sums, cache, names, progress, status=None):
    """The release's archives NAMES from SOURCE (a release download URL or a directory) in CACHE, checked against SUMS (the
    installation environment's list)."""
    want = parse_sha256sums(Path(sums).read_text())
    if missing := [n for n in names if n not in want]:
        raise ValueError(f'{sums} lists no {", ".join(missing)}')
    cache.mkdir(parents=True, exist_ok=True)
    before = progress.done
    for index, name in enumerate(names):
        if status:
            status('archives', index, len(names))
        if not _same(Path(source) / name, cache / name) and _have(cache / name, None, want[name]):
            progress.add((cache / name).stat().st_size)
            continue
        url = f'{str(source).rstrip("/")}/{name}' if re.match(r'https?://', str(source)) else Path(source) / name
        get(url, cache / name, progress, want[name])
    if progress.unknown_archives:
        progress.total += progress.done - before - PREBUILT
        progress.unknown_archives = False
        if progress.add(0) is False:
            raise InterruptedError('download interrupted')
    if status:
        status('archives', len(names), len(names))
    return cache


def apple_members(build):
    """The pinned IPSW of BUILD and {component: member} of what an assembly takes from it."""
    source = _fetch_inputs()['pins']()[build]
    return source, {m['component']: m for m in source['members'] if m['component'] in ASSEMBLY}


def download_member(source, member, directory, progress, mirror=None, status=None):
    """One IPSW member into DIRECTORY (its stored bytes, then the inflated or checked content), from Apple's server or, for a
    test, from MIRROR (a directory holding the members by their file names). A member already there is kept when it
    hashes to its pin; a partial download resumes. Where the pin has the digests of the member's pieces, only the wrong ones are fetched
    again, in this run and the next: STATUS says so meanwhile."""
    final = directory / member['file']
    if _have(final, member['bytes'], member['sha256'], keep=member.get('pieces')):
        progress.add(member.get('compressed', member['bytes']))
        return final
    if mirror:
        get(Path(mirror) / member['file'], final, progress, member['sha256'])
        return final
    hit = cached_apple_member(source.get('build'), member, final, progress)
    if hit is not None:
        return hit
    fetch = _fetch_inputs()
    if final.is_file():
        fetch['reopen'](member, directory)
    # Piano's pins give the extracted size. The ZIP directory supplies the wire size on the first request.
    estimated = member.get('compressed', member['bytes'])
    part = directory / (member['file'] + '.part')
    done, stop = threading.Event(), threading.Event()
    result = {}
    received = repeated = 0   # REPEATED: the bytes fetched again are more to do, so that the count never goes back

    def arrived(count):
        nonlocal received
        received = count + repeated

    def again(count):
        nonlocal repeated
        repeated += count

    def run():
        try:
            result['content'] = fetch['obtain'](source, member, directory, final, 4, arrived, stop, again)
        except BaseException as error:   # noqa: BLE001 - carried to the caller
            result['error'] = error
        done.set()
    threading.Thread(target=run, daemon=True).start()
    reported = 0
    while True:
        finished = done.wait(1)
        if finished and 'error' in result:
            raise result['error']
        extra = repeated
        if 'compressed' in member:
            progress.total += member['compressed'] + extra - estimated
            estimated = member['compressed'] + extra
        got = member['compressed'] + extra if finished else received   # repeat stalled counts so the rate falls to zero
        try:
            if progress.add(got - reported) is False:
                raise InterruptedError('download interrupted')
        except BaseException:
            # The scratch filesystem is unmounted next: no thread may still hold the part.
            stop.set()
            done.wait()
            raise
        if extra and status:
            status('again', max(0, got - member['compressed']), extra, 'bytes')
        if finished:
            break
        reported = got
    content, found = result['content']
    if found != member['sha256']:
        # A chunk that resumed wrong would fail every later attempt the same way: the next one starts the member afresh.
        for path in (content, part, part.with_name(part.name + '.json')):
            path.unlink(missing_ok=True)
        raise ValueError(f'{member["file"]}: SHA-256 {found}, pinned {member["sha256"]}')
    os.replace(content, final)
    part.unlink(missing_ok=True)
    part.with_name(part.name + '.json').unlink(missing_ok=True)
    return final


def decryption_key(member, archive, mirror=None):
    """The key of an Apple Encrypted Archive member, through the FCS key Apple's server (or local cache / MIRROR) holds for it."""
    _, _, values = apple_aea.metadata(archive)
    key_file = Path(mirror or '/nonexistent') / 'keys' / (member['file'] + '.fcs.pem')
    if key_file.is_file():
        return apple_aea.archive_key(values, key_file.read_bytes())
    cached = cached_fcs_key(member, values)
    if cached is not None:
        return cached
    pem = apple_aea.fcs_key_pem(values)
    # No digest of the key is pinned: the archive authenticates the key that opens it, and the plain image has its own SHA-256.
    return apple_aea.archive_key(values, pem)


def download_bytes(members, source, names, archive_sizes):
    """Sizes of the requested archives and IPSW members, using local sizes or the release manifest when available."""
    if names and source and Path(source).is_dir():
        archives = sum((Path(source) / name).stat().st_size for name in names)
    elif names and archive_sizes and all(name in archive_sizes for name in names):
        archives = sum(archive_sizes[name] for name in names)
    else:
        archives = PREBUILT
    return archives + sum(m.get('compressed', m['bytes']) for m in members)


def started(callback, members, source, names=(), archive_sizes=None):
    unknown = bool(names) and not (source and Path(source).is_dir()) and not all(n in (archive_sizes or {}) for n in names)
    return Progress(callback, 'download', download_bytes(members, source, names, archive_sizes), unknown)


def apple_images(source, members, cache, progress, mirror=None, status=None):
    """What an assembly takes from Apple, in CACHE: ({component: file}, [(member, archive, key, plain image)] still to be decrypted).
    What an earlier attempt finished is kept: the system image, which is decrypted straight into the new disk, as the archive, and
    the others as their plain images. The keys come with the archives, so nothing after this needs the network."""
    cache.mkdir(parents=True, exist_ok=True)
    images, encrypted = {}, []
    for index, component in enumerate(ASSEMBLY):
        if status:
            status('apple', index, len(ASSEMBLY))
        member = members[component]
        plain = cache / member['plain'] if member.get('plain') and component != 'OS' else None
        if plain and _have(plain, member['plain_bytes'], member['plain_sha256']):
            progress.add(member.get('compressed', member['bytes']))
            images[component] = plain
            continue
        archive = download_member(source, member, cache, progress, mirror, status)
        if component == 'OS' or plain:
            encrypted.append((member, archive, decryption_key(member, archive, mirror), plain))
            images[component] = plain
        else:
            images[component] = archive
    if status:
        status('apple', len(ASSEMBLY), len(ASSEMBLY))
    return images, encrypted
