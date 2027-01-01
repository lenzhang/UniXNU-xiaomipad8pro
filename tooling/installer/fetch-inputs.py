#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 yzddMr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/fetch-inputs.py.
# The member-by-member download follows GunyahVM's macOS input code (src/gunyahvm/macos_inputs.py) and this repository's
# tooling/k273/ipsw-members.py (BSD-2-Clause-Patent, Copyright (c) 2026 Leo Zhang).
# Changed: the pins are this repository's (tooling/repro/pins*.json), which name a member by path, size, CRC-32 and SHA-256; where it
# lies in the IPSW is read from the server, and nothing is written back into a pin.
"""Fetch the pinned Apple inputs: single members of Apple's restore IPSWs, by HTTP range.

Only the members the build uses are downloaded (about 14 GB of the 26 GB IPSW). The pins (tooling/repro/pins*.json) name, for every
member, the IPSW URL and size, the ZIP entry, its size, CRC-32 and the SHA-256 of its content. A member is downloaded in chunks
over several connections into NAME.part (the chunks done are recorded in NAME.part.json, so an interrupted run resumes where it
stopped), checked against the ZIP CRC-32 and the pinned SHA-256, and only then renamed to NAME. A member already present with its
pinned hash is skipped. Where a pin has the digests of the chunks (tooling/repro/pin-pieces.py), each is checked as it arrives, and a
member that turns out wrong as a whole loses only its wrong chunks (obtain()).

An Apple Encrypted Archive member (*.aea) is decrypted beside it on this host (tooling/linux-build/apple_aea.py; no macOS tools): the
FCS key its metadata names is fetched from Apple once and kept in CACHE/BUILD/keys/, and the plain image's SHA-256 is pinned too.

  fetch-inputs.py list                            identities and components of each pinned IPSW (from the server)
  fetch-inputs.py fetch [--only NAME ...] [--small]      download, check, decrypt
  fetch-inputs.py verify                          rehash every present file against its pin

Common options: --source BUILD, --cache DIR (default: $APPLE_CACHE or ./cache/apple; files go to CACHE/BUILD/), --jobs N (connections
per member, default 6). Nothing fetched here belongs in a source repository.
"""
import argparse
import hashlib
import json
import os
import plistlib
import shutil
import struct
import sys
import threading
import time
import urllib.request
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tooling/linux-build'))
import apple_aea  # noqa: E402
import memory_check  # noqa: E402

PINS = REPO / 'tooling/repro'
CHUNK = 32 << 20
READ = 256 << 10   # match transfer.py
SMALL = 64 << 20
PAGE = 4096
CHECKS = 5   # obtain(): of the whole member in one run, with the wrong chunks fetched again after each that fails; reread(): of one place
REREAD = threading.Lock()
_DEFAULT_OPENER = OPENER = urllib.request.build_opener(apple_aea.AppleRedirect()).open


class Failed(Exception):
    pass


class Damaged(Failed):
    """The member is not the pinned one as a whole, and its pin can tell which chunks are wrong."""


class WrongChunk(OSError):
    """A chunk that is not the pinned one: persistent() asks for it again like for one that was lost."""


# --- HTTP -------------------------------------------------------------------------------------------

def request(url, start=None, end=None, method='GET'):
    headers = {'Accept-Encoding': 'identity', 'User-Agent': 'fetch-inputs/1'}
    if start is not None:
        headers['Range'] = f'bytes={start}-{end}'
    req = urllib.request.Request(apple_aea.official(url), headers=headers, method=method)
    response = apple_aea.open_apple(req, timeout=60) if OPENER is _DEFAULT_OPENER else OPENER(req, timeout=60)
    apple_aea.official(response.geturl())
    return response


def head(url):
    with request(url, method='HEAD') as response:
        return int(response.headers['Content-Length']), response.headers.get('x-amz-meta-digest-sha256')


def get_range(url, start, end, total=None, progress=None, stop=None, check=None):
    """Bytes START to END. PROGRESS(count) hears of what has arrived; STOP, an Event, ends the request at its next read. CHECK(data)
    raises an OSError for data to ask for again."""
    def go_on():
        if stop and stop.is_set():
            raise Failed('download interrupted')

    def get():
        go_on()
        with request(url, start, end) as response:
            if response.status != 206 or (total and response.headers.get('Content-Range') != f'bytes {start}-{end}/{total}'):
                raise OSError(f'not the requested range ({response.status} {response.headers.get("Content-Range")})')
            data = bytearray()
            while block := response.read1(READ):
                go_on()
                data += block
                if progress:
                    progress(len(data))
        if len(data) != end - start + 1:
            raise OSError('short range response')
        if check:
            check(data)
        return data

    try:
        return apple_aea.persistent(get)
    except OSError as error:
        raise Failed(f'{url} {start}-{end}: {error}') from error


# --- ZIP --------------------------------------------------------------------------------------------

class Ipsw:
    """The central directory of a remote ZIP (ZIP64 aware), read with two or three range requests."""

    def __init__(self, url, stop=None):
        self.url = url
        self.size, self.server_sha256 = head(url)
        tail_start = max(0, self.size - (1 << 16) - 22)
        tail = get_range(url, tail_start, self.size - 1, self.size, stop=stop)
        at = tail.rfind(b'PK\x05\x06')
        if at < 0:
            raise Failed('no ZIP end of central directory')
        count, cd_size, cd_offset = struct.unpack_from('<HII', tail, at + 10)
        if 0xffff in (count,) or 0xffffffff in (cd_size, cd_offset):
            locator = tail.rfind(b'PK\x06\x07', 0, at)
            (record_at,) = struct.unpack_from('<Q', tail, locator + 8)
            record = get_range(url, record_at, record_at + 55, self.size, stop=stop)
            if record[:4] != b'PK\x06\x06':
                raise Failed('bad ZIP64 end of central directory')
            count, cd_size, cd_offset = struct.unpack_from('<QQQ', record, 32)
        directory = get_range(url, cd_offset, cd_offset + cd_size - 1, self.size, stop=stop)
        self.entries, at = {}, 0
        while at < len(directory):
            if directory[at:at + 4] != b'PK\x01\x02':
                raise Failed('bad ZIP central directory')
            method, crc, csize, usize = struct.unpack_from('<H4xIII', directory, at + 10)
            nlen, elen, clen = struct.unpack_from('<HHH', directory, at + 28)
            (offset,) = struct.unpack_from('<I', directory, at + 42)
            name = directory[at + 46:at + 46 + nlen].decode()
            extra, e = directory[at + 46 + nlen:at + 46 + nlen + elen], 0
            while e + 4 <= len(extra):
                tag, length = struct.unpack_from('<HH', extra, e)
                if tag == 1:
                    values = list(struct.unpack_from('<' + 'Q' * (length // 8), extra, e + 4))
                    if usize == 0xffffffff:
                        usize = values.pop(0)
                    if csize == 0xffffffff:
                        csize = values.pop(0)
                    if offset == 0xffffffff:
                        offset = values.pop(0)
                e += 4 + length
            self.entries[name] = {'header': offset, 'method': method, 'compressed': csize, 'bytes': usize,
                                  'crc32': f'{crc:08x}'}
            at += 46 + nlen + elen + clen
        if len(self.entries) != count:
            raise Failed(f'central directory: {len(self.entries)} entries, the end record says {count}')

    def read(self, name):
        entry = self.entries[name]
        start = data_start(self.url, entry['header'], entry['method'], self.size)
        raw = get_range(self.url, start, start + entry['compressed'] - 1, self.size)
        return zlib.decompress(raw, -15) if entry['method'] == 8 else raw

    def identity(self, device_class):
        manifest = plistlib.loads(self.read('BuildManifest.plist'))
        for item in manifest['BuildIdentities']:
            info = item['Info']
            if info.get('DeviceClass') == device_class and info.get('RestoreBehavior') == 'Erase':
                return manifest, item
        raise Failed(f'no Erase identity for {device_class}')


def data_start(url, header, method, total, stop=None):
    local = get_range(url, header, header + 29, total, stop=stop)
    if local[:4] != b'PK\x03\x04':
        raise Failed(f'{url}: no local header at {header}: the IPSW no longer has the pinned layout')
    (local_method,) = struct.unpack_from('<H', local, 8)
    nlen, elen = struct.unpack_from('<HH', local, 26)
    if local_method != method:
        raise Failed(f'{url}: the member at {header} changed its method')
    return header + 30 + nlen + elen


# --- pins -------------------------------------------------------------------------------------------

def pins(directory=PINS):
    """{build: source} of every pins*.json; a source holds the IPSW's url, bytes, build and identity, and its members."""
    sources = {}
    documents = [json.loads(path.read_text()) for path in sorted(directory.glob('pins*.json'))]
    # By content: pins.json names the build of one of the others again, and only that one has the chunks' digests.
    pieces = {pin['sha256']: pin['pieces'] for data in documents for pin in data['members'] if 'pieces' in pin}
    for data in documents:
        ipsw = data['ipsw']
        members = []
        for pin in data['members']:
            member = {key: pin[key] for key in ('file', 'component', 'path', 'crc32', 'sha256')}
            member.update(source=ipsw['build'], bytes=pin['size'])
            if plain := pin.get('decrypted'):
                member.update(plain=plain['file'], plain_bytes=plain['size'], plain_sha256=plain['sha256'])
            if (found := pieces.get(pin['sha256'])) and found['bytes'] == CHUNK:
                member['pieces'] = found['sha256_128'].split()
            members.append(member)
        sources[ipsw['build']] = dict(url=ipsw['url'], bytes=ipsw['size'], build=ipsw['build'], identity=ipsw['identity'],
                                      server_sha256=ipsw['server_sha256'], members=members)
    return sources


def locate(source, member, stop=None):
    """Add to MEMBER where SOURCE's server holds it: header, method and compressed size. The directory is read once a run."""
    if 'compressed' in member:
        return
    if 'entries' not in source:
        ipsw = Ipsw(source['url'], stop)
        if (ipsw.size, ipsw.server_sha256) != (source['bytes'], source['server_sha256']):
            raise Failed(f'{source["url"]}: the server now has another file ({ipsw.size} bytes, {ipsw.server_sha256})')
        source['entries'] = ipsw.entries
    entry = source['entries'].get(member['path'])
    if entry is None or (entry['bytes'], entry['crc32']) != (member['bytes'], member['crc32']):
        raise Failed(f'{member["path"]}: the IPSW holds {entry}, the pin is {member["bytes"]} bytes, CRC-32 {member["crc32"]}')
    member.update(entry)


# --- download ---------------------------------------------------------------------------------------

def sha256_file(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def present(path, size, sha256, verify):
    """PATH holds SIZE bytes of SHA256. A sidecar PATH.sha256 (size, mtime, digest) saves a rehash."""
    if not path.is_file() or path.is_symlink() or path.stat().st_size != size or not sha256:
        return False
    record = path.with_name(path.name + '.sha256')
    stat = path.stat()
    if not verify and record.is_file():
        try:
            data = json.loads(record.read_text())
            if data == {'bytes': stat.st_size, 'mtime_ns': stat.st_mtime_ns, 'sha256': sha256}:
                return True
        except ValueError:
            pass
    actual = sha256_file(path)
    if actual != sha256:
        return False
    remember(path, actual)
    return True


def remember(path, sha256):
    stat = path.stat()
    path.with_name(path.name + '.sha256').write_text(
        json.dumps({'bytes': stat.st_size, 'mtime_ns': stat.st_mtime_ns, 'sha256': sha256}) + '\n')


def digest128(data):
    return hashlib.sha256(data).hexdigest()[:32]


def chunk_digests(member):
    """The pinned digests of MEMBER's chunks once it is located, or None."""
    pieces = member.get('pieces')
    return pieces if pieces and len(pieces) == (member['compressed'] + CHUNK - 1) // CHUNK else None


def difference(wrong, right):
    """How WRONG differs from RIGHT, for the log and without a byte of either: a weak memory cell leaves single bits, a stray or lost
    write whole pages, one that was never written blank ones. (Of two unrelated pages about 16 bytes agree.)"""
    count = bits = pages = whole = blank = 0
    first = last = None
    for at in range(0, len(right), PAGE):
        page = wrong[at:at + PAGE]
        if page == right[at:at + PAGE]:
            continue
        other = int.from_bytes(page) ^ int.from_bytes(right[at:at + PAGE])
        marks = other.to_bytes(PAGE)[-len(page):]
        here = len(page) - marks.count(0)
        if first is None:
            first = at + len(page) - len(marks.lstrip(b'\0'))
        last = at + len(marks.rstrip(b'\0')) - 1
        count, bits, pages = count + here, bits + other.bit_count(), pages + 1
        whole += here >= len(page) * 15 // 16
        blank += not any(page)
    if not pages:
        return 'no difference any more: read again, they were right'
    return (f'{count} bytes ({bits} bits) from {first} to {last} of {len(right)}, in {pages} pages of 4 KiB: {whole} wrong as a whole, '
            f'{blank} blank')


def stored_blocks(path):
    """The chunks of the file PATH from the storage. Each passes through the same little memory: where some of 24 GB is bad, a file of 10
    GiB that stays cached, twice, meets it every time."""
    with open(path, 'rb') as stream:
        os.fsync(stream.fileno())
        apple_aea.forget_pages(stream.fileno())
        while block := stream.read(CHUNK):
            yield block
            apple_aea.forget_pages(stream.fileno())


def cached_blocks(path):
    with open(path, 'rb') as stream:
        while block := stream.read(16 << 20):
            yield block


def read_back(member, part, stop=None):
    """The chunks of PART which the storage gives back wrong."""
    wrong = []
    for index, (pinned, chunk) in enumerate(zip(chunk_digests(member), stored_blocks(part), strict=True)):
        if stop and stop.is_set():
            raise Failed('download interrupted')
        if digest128(chunk) != pinned:
            wrong.append(index)
    return wrong


def write_state(path, state):
    temporary = path.with_name(path.name + '.new')
    temporary.write_text(json.dumps(state))
    os.replace(temporary, path)


def unreliable(member):
    """What the user is told once fetching again did not help."""
    memory_check.suspect()
    count = member['wrong']
    return Failed(f'这台平板的内存或存储已 {count} 次返回错误的数据（{member["file"]}），重新下载出错的部分后仍然如此。正确的部分都已保留：'
                  f'点“重试”会从这里继续，不会从头下载。 / This tablet\'s memory or storage returned wrong data {count} times '
                  f'({member["file"]}), also after the wrong parts were downloaded again. What is right is kept: Try again goes on from here')


def download(source, member, directory, jobs, progress=None, stop=None):
    """The member's stored bytes into NAME.part, chunk by chunk; return the part file. PROGRESS(bytes) hears of every read,
    from the threads that make it; STOP: get_range's. A chunk that is not the pinned one is asked for again and not written."""
    locate(source, member, stop)
    name, total = member['file'], member['compressed']
    part, state_path = directory / (name + '.part'), directory / (name + '.part.json')
    state = {}
    if part.exists() and state_path.exists():
        try:
            state = json.loads(state_path.read_text())
        except ValueError:
            state = {}
    if state.get('path') != member['path'] or state.get('chunk') != CHUNK or state.get('bytes') != total:
        state = {}
    chunks = (total + CHUNK - 1) // CHUNK
    digests = chunk_digests(member)
    done = set(state.get('done', []))
    stale = set(state.get('wrong', []))   # chunks the storage gave back wrong: still there, to be compared
    missing = [i for i in range(chunks) if i not in done]
    need = sum(min(CHUNK, total - i * CHUNK) for i in missing)
    if shutil.disk_usage(directory).free < need + (1 << 30):
        raise Failed(f'{name}: not enough free space in {directory} for {need >> 20} MiB')
    start = state.get('start') or data_start(source['url'], member['header'], member['method'], source['bytes'], stop)
    lock, errors, received = threading.Lock(), [], [total - need]
    queue = list(missing)
    fd = os.open(part, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o644)

    def save():
        write_state(state_path, {'path': member['path'], 'start': start, 'chunk': CHUNK, 'bytes': total, 'done': sorted(done),
                                 'wrong': sorted(stale)})

    arrived = total - need   # with what incomplete chunks have so far, which a retry fetches again

    def worker():
        def check(data):
            if digest128(data) != digests[index]:
                arrivals.append(data)
                del arrivals[1:]   # the first is described
                with lock:
                    member['wrong'] = member.get('wrong', 0) + 1
                print(f'PIECE {name} {index}: wrong on arrival', flush=True)
                raise WrongChunk(f'chunk {index} arrived wrong')

        def advance(count):
            nonlocal arrived, high
            if count > high:
                with lock:
                    arrived += count - high
                    progress(arrived)
                high = count

        try:
            while not errors:
                with lock:
                    if not queue:
                        return
                    index = queue.pop(0)
                first = index * CHUNK
                length = min(CHUNK, total - first)
                high, arrivals = 0, []
                data = get_range(source['url'], start + first, start + first + length - 1, source['bytes'],
                                 advance if progress else None, stop, check if digests else None)
                if arrivals:
                    print(f'PIECE {name} {index}: right now; on arrival {difference(arrivals.pop(), data)}', flush=True)
                    memory_check.suspect()   # only now: the memory the wrong ones were in is free again
                if index in stale:
                    print(f'PIECE {name} {index}: right now; on the storage {difference(os.pread(fd, length, first), data)}', flush=True)
                written = os.pwrite(fd, data, first)
                if written != length:
                    raise OSError(f'short write at {first}: {written} of {length} bytes')
                with lock:
                    done.add(index)
                    stale.discard(index)
                    received[0] += length
                    save()
        except (Failed, OSError) as error:
            errors.append(error)

    try:
        os.ftruncate(fd, total)
        save()
        if stale:   # a second reading, not what the first left in memory
            os.fsync(fd)
            apple_aea.forget_pages(fd)
        if progress:
            progress(arrived)
        threads = [threading.Thread(target=worker, daemon=True) for _ in range(max(1, min(jobs, len(missing))))]
        began, last = time.monotonic(), time.monotonic()
        first_received = received[0]
        for thread in threads:
            thread.start()
        while any(t.is_alive() for t in threads):
            time.sleep(1)
            if time.monotonic() - last >= 60:
                last = time.monotonic()
                rate = (received[0] - first_received) / (last - began)
                print(f'{name}: {received[0] >> 20}/{total >> 20} MiB, {rate / 1e6:.1f} MB/s', flush=True)
        os.fsync(fd)
    finally:
        os.close(fd)
    if any(isinstance(error.__cause__, WrongChunk) for error in errors):
        raise unreliable(member)
    if errors:
        raise Failed(f'{name}: the download keeps failing ({errors[0]}); run again to resume')
    if len(done) != chunks:
        raise Failed(f'{name}: incomplete download; run again to resume')
    return part


def finish(member, part, final, blocks=cached_blocks):
    """Check the downloaded entry, read with BLOCKS, against the ZIP CRC-32; return (path of the content, its sha256). What does not match
    is removed; where the pin knows the chunks, the part stays for obtain()."""
    def reject(reason):
        if chunk_digests(member):
            if content != part:
                content.unlink(missing_ok=True)
            raise Damaged(f'{member["file"]}: {reason}')
        for path in {part, content}:
            path.unlink(missing_ok=True)
        part.with_name(part.name + '.json').unlink(missing_ok=True)
        raise Failed(f'{member["file"]}: {reason}: removed, run again')

    crc, sha, size = 0, hashlib.sha256(), 0
    if member['method'] == 8:
        content = final.with_name(final.name + '.inflate')
        engine = zlib.decompressobj(-15)
        try:
            with open(content, 'wb') as out:
                for block in blocks(part):
                    data = engine.decompress(block)
                    crc, size = zlib.crc32(data, crc), size + len(data)
                    sha.update(data)
                    out.write(data)
                data = engine.flush()
                crc, size = zlib.crc32(data, crc), size + len(data)
                sha.update(data)
                out.write(data)
            if not engine.eof:
                reject('incomplete deflate stream')
        except zlib.error as error:
            reject(error)
    elif member['method'] == 0:
        content = part
        for block in blocks(part):
            crc, size = zlib.crc32(block, crc), size + len(block)
            sha.update(block)
    else:
        raise Failed(f'{member["file"]}: ZIP method {member["method"]}')
    if size != member['bytes'] or f'{crc:08x}' != member['crc32']:
        reject(f'{size} bytes, CRC-32 {crc:08x}; the ZIP says {member["bytes"]}, {member["crc32"]}')
    return content, sha.hexdigest()


def obtain(source, member, directory, final, jobs, progress=None, stop=None, again=None):
    """download() and finish(). Where the pin knows the chunks and the whole does not match, the chunks are read back from the storage and
    only the wrong ones are fetched again, CHECKS times at the most; what is right stays for the next run too. AGAIN(bytes) hears of
    what will be fetched again."""
    state_path, blocks = directory / (member['file'] + '.part.json'), cached_blocks
    for _ in range(CHECKS):
        part = download(source, member, directory, jobs, progress, stop)
        try:
            return finish(member, part, final, blocks)
        except Damaged as error:
            print(error, flush=True)
        blocks = stored_blocks
        wrong = read_back(member, part, stop)
        memory_check.suspect()
        member['wrong'] = member.get('wrong', 0) + max(1, len(wrong))
        if not wrong:
            print(f'PIECE {member["file"]}: all right on the storage, the wrong bytes were in memory only', flush=True)
            continue
        for index in wrong:
            print(f'PIECE {member["file"]} {index}: wrong when read back from the storage', flush=True)
        state = json.loads(state_path.read_text())
        write_state(state_path, dict(state, done=sorted(set(state['done']) - set(wrong)), wrong=wrong))
        if again:
            again(sum(min(CHUNK, member['compressed'] - index * CHUNK) for index in wrong))
    raise unreliable(member)


def reopen(member, directory, wrong=()):
    """A finished member that has its size but no longer its pinned content is a part again with every chunk there but the WRONG ones:
    obtain() finds what else is wrong."""
    part = directory / (member['file'] + '.part')
    os.replace(directory / member['file'], part)
    write_state(part.with_name(part.name + '.json'), {'path': member['path'], 'chunk': CHUNK, 'bytes': member['bytes'],
                                                      'done': sorted(set(range(len(member['pieces']))) - set(wrong)), 'wrong': wrong})


def reread(source, member, directory, at, wrong):
    """The bytes at AT of the finished member in DIRECTORY, of which a reader got WRONG: once more from the storage. Where that did not help,
    the chunks they are in are checked and the wrong ones fetched again. CHECKS times at the most for one place."""
    final, name = directory / member['file'], member['file']
    with REREAD:
        member['wrong'] = member.get('wrong', 0) + 1
        tries = member.setdefault('tries', {})
        tries[at] = tries.get(at, 0) + 1
        if tries[at] == CHECKS:
            raise unreliable(member)
        with open(final, 'rb') as stream:   # fetching again renames the file, and it stays the same one
            fd = stream.fileno()
            apple_aea.forget_pages(fd)
            memory_check.suspect()
            if tries[at] > 1 and member.get('pieces'):
                bad = [index for index in range(at // CHUNK, (at + len(wrong) - 1) // CHUNK + 1)
                       if digest128(os.pread(fd, CHUNK, index * CHUNK)) != member['pieces'][index]]
                if bad:
                    print(f'PIECE {name} {bad}: wrong on the storage after it was right', flush=True)
                    reopen(member, directory, bad)
                    part = download(source, member, directory, len(bad))
                    os.replace(part, final)
                    part.with_name(part.name + '.json').unlink()
                    apple_aea.forget_pages(fd)
            data = os.pread(fd, len(wrong), at)
        found = 'the same again' if data == wrong else difference(wrong, data)
        print(f'READ {name} {at}: wrong; from the storage now, try {tries[at]}: {found}', flush=True)
        return data


def fetch_member(source, member, cache, jobs, verify):
    directory = cache / source['build']
    directory.mkdir(parents=True, exist_ok=True)
    final = directory / member['file']
    if present(final, member['bytes'], member['sha256'], verify):
        print(f'{member["file"]}: present', flush=True)
    else:
        if final.exists():
            print(f'{member["file"]}: present but not the pinned content; fetching again', flush=True)
        print(f'{member["file"]}: {member["bytes"] >> 20} MiB from {source["build"]}', flush=True)
        began = time.monotonic()
        content, digest = obtain(source, member, directory, final, jobs)
        part = directory / (member['file'] + '.part')
        if digest != member['sha256']:
            content.unlink()
            part.unlink(missing_ok=True)
            raise Failed(f'{member["file"]}: sha256 {digest}, pinned {member["sha256"]}: removed')
        os.replace(content, final)
        part.unlink(missing_ok=True)
        (directory / (member['file'] + '.part.json')).unlink(missing_ok=True)
        remember(final, digest)
        seconds = time.monotonic() - began
        print(f'{member["file"]}: ok, {member["compressed"] / max(seconds, 1e-3) / 1e6:.1f} MB/s, sha256 {digest}', flush=True)
    if member.get('plain'):
        decrypt_member(member, final, directory, verify)


def decrypt_member(member, archive, directory, verify):
    plain = directory / member['plain']
    if present(plain, member['plain_bytes'], member['plain_sha256'], verify):
        print(f'{member["plain"]}: present', flush=True)
        return
    _, _, values = apple_aea.metadata(archive)
    keys = directory / 'keys'
    keys.mkdir(exist_ok=True)
    pem_path = keys / (member['file'] + '.fcs.pem')
    if pem_path.is_file():
        pem = pem_path.read_bytes()
    else:
        pem = apple_aea.fcs_key_pem(values)
        temporary = pem_path.with_name(pem_path.name + '.new')
        temporary.write_bytes(pem)
        os.chmod(temporary, 0o600)
        os.replace(temporary, pem_path)
    key = apple_aea.archive_key(values, pem)
    print(f'{member["file"]}: decrypting to {member["plain"]}', flush=True)
    partial = plain.with_name(plain.name + '.part')
    partial.unlink(missing_ok=True)
    began = time.monotonic()
    size, digest = apple_aea.decrypt(archive, partial, key, workers=min(8, os.cpu_count() or 1))
    if digest != member['plain_sha256']:
        partial.unlink()
        raise Failed(f'{member["plain"]}: sha256 {digest}, pinned {member["plain_sha256"]}')
    os.replace(partial, plain)
    remember(plain, digest)
    print(f'{member["plain"]}: ok, {size} bytes in {time.monotonic() - began:.0f} s, sha256 {digest}', flush=True)


# --- commands ---------------------------------------------------------------------------------------

def command_list(sources, args):
    for name, source in sources.items():
        ipsw = Ipsw(source['url'], stop)
        manifest = plistlib.loads(ipsw.read('BuildManifest.plist'))
        print(f'{name}: {manifest["ProductVersion"]} ({manifest["ProductBuildVersion"]}), {ipsw.size} bytes, '
              f'server sha256 {ipsw.server_sha256}')
        classes = sorted({(i['Info'].get('DeviceClass'), i['Info'].get('RestoreBehavior')) for i in manifest['BuildIdentities']})
        print('  identities: ' + ', '.join(f'{c}/{b}' for c, b in classes))
        _, identity = ipsw.identity(source['identity'])
        for key, value in sorted(identity['Manifest'].items()):
            path = value.get('Info', {}).get('Path')
            entry = ipsw.entries.get(path) if path else None
            if entry:
                print(f'  {entry["compressed"] >> 20:8d} MiB  {key:40s} {path}')


def selected(sources, args):
    found = [(source, m) for source in sources.values() for m in source['members']]
    if args.only:
        found = [(s, m) for s, m in found if m['file'] in args.only or m['component'] in args.only or m.get('plain') in args.only]
        if not found:
            raise Failed(f'no member named {args.only}')
    if args.small:
        found = [(s, m) for s, m in found if m['bytes'] <= SMALL]
    return sorted(found, key=lambda item: item[1]['bytes'])


def command_fetch(sources, args):
    for source, member in selected(sources, args):
        fetch_member(source, member, args.cache, args.jobs, False)


def command_verify(sources, args):
    bad = 0
    for source, member in selected(sources, args):
        directory = args.cache / source['build']
        for name, size, digest in [(member['file'], member['bytes'], member['sha256'])] + \
                ([(member['plain'], member['plain_bytes'], member['plain_sha256'])] if member.get('plain') else []):
            path = directory / name
            if not path.exists():
                print(f'{name}: absent')
                bad += 1
            elif present(path, size, digest, True):
                print(f'{name}: ok')
            else:
                print(f'{name}: DIFFERS from the pin')
                bad += 1
    if bad:
        raise Failed(f'{bad} files absent or different')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', choices=['list', 'fetch', 'verify'])
    parser.add_argument('--cache', type=Path, default=Path(os.environ.get('APPLE_CACHE', 'cache/apple')))
    parser.add_argument('--source')
    parser.add_argument('--only', nargs='+')
    parser.add_argument('--small', action='store_true', help=f'only members up to {SMALL >> 20} MiB')
    parser.add_argument('--jobs', type=int, default=6)
    args = parser.parse_args()
    sources = {name: source for name, source in pins().items() if args.source in (None, name)}
    try:
        {'list': command_list, 'fetch': command_fetch, 'verify': command_verify}[args.command](sources, args)
    except (Failed, apple_aea.Invalid, OSError) as error:
        raise SystemExit(f'fetch-inputs: {error}')


if __name__ == '__main__':
    main()
