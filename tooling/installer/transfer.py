# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build-support/tablet.py (the download half).
# Changed: the pins are this repository's, a file copied onto itself is only checked, and the parts of the
# assembly that are not transfers are elsewhere.
"""The transfers of an installation on the tablet: a release's files over several connections, Apple's members through fetch-inputs.py.
Every one of them goes on where an earlier attempt or a lost connection stopped, is checked against its pinned SHA-256 and only then
gets its name. The HTTP proxy of the session (network.Network.use_proxy) and the system's certificates hold for all of them."""
import errno
import hashlib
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
PROXY_ENVS = ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY')
PROBE_TIMEOUT, PROBE_TRIES = 15, 2
USB_SYSFS = Path('/sys/class/block')
USB_DEV = Path('/dev')
INSTALLER_ENV_META = Path('/etc/piano-installer.json')
BUILT_IN_SUMS = Path('/opt/piano/prebuilt.sha256')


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


def _have(path, size, sha256):
    """PATH holds SIZE bytes (None: any) of SHA256; a file that does not is removed."""
    path = Path(path)
    if not path.is_file():
        return False
    if (size is None or path.stat().st_size == size) and digest(path) == sha256:
        return True
    path.unlink()
    return False


def digest(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def get(url, destination, progress, sha256=None):
    """URL (or a local path) into DESTINATION, checked against SHA256."""
    if re.match(r'https?://', str(url)):
        def check(part):
            _check(url, part, sha256)
        check.verified = bool(sha256)
        check.sha256 = sha256
        return download(url, destination, progress, check)
    if _same(url, destination):
        if sha256 and (found := digest(url)) != sha256:   # the only copy: it stays
            raise ValueError(f'{url}: SHA-256 {found}, expected {sha256}')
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
    if sha256 and (found := digest(path)) != sha256:
        Path(path).unlink()
        raise ValueError(f'{url}: SHA-256 {found}, expected {sha256}')


def _has_proxy():
    return any(os.environ.get(name, '').strip() for name in PROXY_ENVS)


def mirror_urls(url, allow_mirrors=False):
    """Candidate URLs for URL: origin first (via session proxy if configured), followed by built-in domestic GitHub
    accelerator mirrors (connected directly, bypassing any broken proxy) ONLY when the caller enforces cryptographic
    SHA-256 / self-image verification on the downloaded payload."""
    text = str(url)
    if not allow_mirrors or not text.startswith(GITHUB_PREFIXES):
        return [text]
    return [text, *(f'{prefix.rstrip("/")}/{text}' for prefix in GITHUB_MIRRORS)]


def _usb_enabled():
    return USB_SYSFS != Path('/sys/class/block') or (os.geteuid() == 0 and INSTALLER_ENV_META.is_file())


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


def _mount_usb_ro(dev, mount_dir):
    for cmd in (['mount', '-o', 'ro', str(dev), str(mount_dir)],
                ['mount', '-t', 'ext4', '-o', 'ro,noload', str(dev), str(mount_dir)]):
        done = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)
        if done.returncode == 0:
            return True
    return False


def _umount_usb(mount_dir):
    subprocess.run(['umount', str(mount_dir)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)


def usb_cached_file(filename, destination, progress, check):
    """Look for pre-downloaded FILENAME on attached read-only USB partitions matching CHECK / expected SHA-256 before
    downloading over Wi-Fi. Returns Path(destination) on a verified hit, or None."""
    if not filename or not getattr(check, 'verified', False):
        return None
    sha256 = getattr(check, 'sha256', None)
    if not sha256 and BUILT_IN_SUMS.is_file():
        try:
            sha256 = parse_sha256sums(BUILT_IN_SUMS.read_text()).get(filename)
        except OSError:
            sha256 = None
    devices = _usb_partitions()
    if not devices:
        return None
    destination = Path(destination)
    usb_part = destination.with_name(destination.name + '.usb.part')
    part = destination.with_name(destination.name + '.part')
    parent_tmp = Path('/run/piano') if Path('/run/piano').is_dir() else None
    for dev in devices:
        mount_dir = Path(tempfile.mkdtemp(prefix='usb-cache-', dir=parent_tmp))
        mounted = False
        try:
            mounted = _mount_usb_ro(dev, mount_dir)
            if not mounted:
                continue
            try:
                subdirs = [p for p in sorted(mount_dir.iterdir()) if p.is_dir() and not p.name.startswith('.')]
            except OSError:
                continue
            for folder in (mount_dir, *subdirs):
                candidate = folder / filename
                try:
                    if not candidate.is_file():
                        continue
                except OSError:
                    continue
                sums_path = folder / 'PREBUILT-SHA256SUMS'
                if sha256 and sums_path.is_file():
                    try:
                        listed = parse_sha256sums(sums_path.read_text(errors='ignore')).get(filename)
                    except OSError:
                        listed = None
                    if listed and listed != sha256:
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
        finally:
            if mounted:
                _umount_usb(mount_dir)
            try:
                mount_dir.rmdir()
            except OSError:
                pass
    return None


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
            for attempt in range(PROBE_TRIES):
                try:
                    self.take(timeout=PROBE_TIMEOUT)
                    break
                except OSError as error:
                    if isinstance(error, urllib.error.HTTPError) and error.code not in (408, 429, 500, 502, 503, 504):
                        self.error = error
                        return
                    if len(self.data) > 0:
                        break
                    if attempt + 1 >= PROBE_TRIES:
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
    hit = usb_cached_file(filename, destination, progress, check)
    if hit is not None:
        return hit
    part = destination.with_name(destination.name + '.part')
    candidates = mirror_urls(url, allow_mirrors=bool(getattr(check, 'verified', False)))
    had_initial_part = part.is_file() and part.stat().st_size > 0
    told = 0
    last_error = None
    index = 0
    while index < len(candidates):
        candidate = candidates[index]
        has_fallback = index + 1 < len(candidates)
        try:
            told = _download_stream(candidate, destination, part, progress, told, fast_probe=has_fallback,
                                    bypass_proxy=(index > 0 and _has_proxy()))
        except InterruptedError:
            raise
        except OSError as error:
            last_error = error
            cause = error.__cause__
            if index == 0 and isinstance(cause, urllib.error.HTTPError) and cause.code == 404:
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
            last_error = error
            index += 1
            continue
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


def download_member(source, member, directory, progress, mirror=None):
    """One IPSW member into DIRECTORY (its stored bytes, then the inflated or checked content), from Apple's server or, for a
    test, from MIRROR (a directory holding the members by their file names). A member already there is kept when it
    hashes to its pin; a partial download resumes."""
    final = directory / member['file']
    if _have(final, member['bytes'], member['sha256']):
        progress.add(member.get('compressed', member['bytes']))
        return final
    if mirror:
        get(Path(mirror) / member['file'], final, progress, member['sha256'])
        return final
    fetch = _fetch_inputs()
    # Piano's pins give the extracted size. The ZIP directory supplies the wire size on the first request.
    estimated = member.get('compressed', member['bytes'])
    part = directory / (member['file'] + '.part.json')
    done, stop = threading.Event(), threading.Event()
    result = {}
    received = 0

    def arrived(count):
        nonlocal received
        received = count

    def run():
        try:
            result['part'] = fetch['download'](source, member, directory, 4, arrived, stop)
        except BaseException as error:   # noqa: BLE001 - carried to the caller
            result['error'] = error
        done.set()
    threading.Thread(target=run, daemon=True).start()
    reported = 0
    while True:
        finished = done.wait(1)
        if finished and 'error' in result:
            raise result['error']
        if 'compressed' in member:
            progress.total += member['compressed'] - estimated
            estimated = member['compressed']
        got = member['compressed'] if finished else received   # repeat stalled counts so the rate falls to zero
        try:
            if progress.add(got - reported) is False:
                raise InterruptedError('download interrupted')
        except BaseException:
            # The scratch filesystem is unmounted next: no thread may still hold the part.
            stop.set()
            done.wait()
            raise
        if finished:
            break
        reported = got
    content, found = fetch['finish'](member, result['part'], final)
    if found != member['sha256']:
        # A chunk that resumed wrong would fail every later attempt the same way: the next one starts the member afresh.
        for path in (content, result['part'], part):
            path.unlink(missing_ok=True)
        raise ValueError(f'{member["file"]}: SHA-256 {found}, pinned {member["sha256"]}')
    os.replace(content, final)
    result['part'].unlink(missing_ok=True)
    part.unlink(missing_ok=True)
    return final


def decryption_key(member, archive, mirror=None):
    """The key of an Apple Encrypted Archive member, through the FCS key Apple's server (or MIRROR) holds for it."""
    _, _, values = apple_aea.metadata(archive)
    key_file = Path(mirror or '/nonexistent') / 'keys' / (member['file'] + '.fcs.pem')
    pem = key_file.read_bytes() if key_file.is_file() else apple_aea.fcs_key_pem(values)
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
        archive = download_member(source, member, cache, progress, mirror)
        if component == 'OS' or plain:
            encrypted.append((member, archive, decryption_key(member, archive, mirror), plain))
            images[component] = plain
        else:
            images[component] = archive
    if status:
        status('apple', len(ASSEMBLY), len(ASSEMBLY))
    return images, encrypted
