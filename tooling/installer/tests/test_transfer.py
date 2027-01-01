#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_network.py and tests/image/test_tablet_assembly.py.
# Changed: this repository's modules and pins, and the cases marked below.
"""Release files, Apple's members and the archives' key over a network that loses connections, ignores ranges or names no length."""
import contextlib
import errno
import hashlib
import hmac
import http.client
import http.server
import io
import json
import os
from pathlib import Path
import runpy
import struct
import sys
import tempfile
import threading
import time
import types
import unittest
from unittest import mock
import urllib.error
import zipfile
import zlib

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import assembly  # noqa: E402
import macos_release  # noqa: E402
import progress as shown_progress  # noqa: E402
import transfer  # noqa: E402
import memory_check  # noqa: E402 - where transfer.py puts the path
from transfer import apple_aea  # noqa: E402

FETCH = transfer._fetch_inputs()
FCS_METADATA = {'com.apple.wkms.fcs-key-url': b'https://wkms-public.apple.com/fcs-keys/key'}


class Found(unittest.TestCase):
    """A file goes only when its storage has it wrong, not when it was read wrong once (W-532)."""

    def test_the_storage_is_asked_before_a_file_is_wrong(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder, 'kernel')
            path.write_bytes(b'kernel')
            right = hashlib.sha256(b'kernel').hexdigest()
            for reads, result, asked in (([right], right, 0), (['bad', right], right, 1), (['bad', 'bad'], 'bad', 1)):
                with mock.patch.object(transfer, 'digest', side_effect=reads), mock.patch.object(apple_aea, 'forget_pages') as forget:
                    self.assertEqual(transfer.found(path, right), result)
                self.assertEqual(forget.call_count, asked)


class DecryptionKey(unittest.TestCase):
    """fcs_key_pem over a network that ANSWERS as listed: an exception, or the key's bytes."""

    def setUp(self):
        self.get = apple_aea.fcs_key_pem
        sleep = mock.patch.object(apple_aea.time, 'sleep')
        self.sleep = sleep.start()
        self.addCleanup(sleep.stop)

    def opener(self, answers):
        self.asked = []

        def open_(request, timeout):
            self.asked.append(request.full_url)
            answer = answers[min(len(self.asked), len(answers)) - 1]
            if isinstance(answer, Exception):
                raise answer
            reply = io.BytesIO(answer)
            reply.geturl = lambda: request.full_url
            return reply
        return open_

    def test_a_lost_connection_is_tried_again(self):
        lost = [http.client.RemoteDisconnected('Remote end closed connection without response'),
                urllib.error.URLError(ConnectionResetError(104, 'Connection reset by peer')),
                http.client.IncompleteRead(b'-----')]
        self.assertEqual(self.get(FCS_METADATA, self.opener([*lost, b'PEM'])), b'PEM')
        self.assertEqual((len(self.asked), self.sleep.call_count), (4, 3))

    def test_the_error_names_the_server_and_what_is_missing(self):
        lost = http.client.RemoteDisconnected('Remote end closed connection without response')
        with self.assertRaises(OSError) as caught:
            self.get(FCS_METADATA, self.opener([lost]))
        self.assertGreater(len(self.asked), 1)
        # setup_server.fail shows the first 300 characters.
        for part in ('decryption key', 'wkms-public.apple.com', 'closed connection', 'image itself is kept', 'try again'):
            self.assertIn(part, str(caught.exception)[:300])

    def test_a_refusal_is_not_repeated(self):
        refused = urllib.error.HTTPError('https://wkms-public.apple.com/', 404, 'Not Found', {}, None)
        with self.assertRaises(OSError):
            self.get(FCS_METADATA, self.opener([refused]))
        self.assertEqual(len(self.asked), 1)


class Asset(http.server.BaseHTTPRequestHandler):
    """A release asset, over server.answers connections that close after server.each bytes."""

    def do_GET(self):
        server, at = self.server, 0
        end = len(server.content)
        if (asked := self.headers.get('Range')) and server.ranges:
            at, last = map(int, asked.removeprefix('bytes=').split('-'))
            end = min(end, last + 1)
        server.asked.append(at)
        time.sleep(server.silent)
        if len(server.asked) > server.answers or len(server.asked) <= server.busy:
            self.send_error(503)
            return
        if server.refuse or at >= len(server.content):
            self.send_error(server.refuse or 416)
            return
        self.send_response(206 if server.ranges else 200)
        if server.sized:
            self.send_header('Content-Length', str(end - at))
        else:
            self.close_connection = True
        if server.ranges:
            self.send_header('Content-Range', f'bytes {at}-{end - 1}/{len(server.content)}')
        self.end_headers()
        self.wfile.write(server.content[at:min(end, at + server.each)])

    def log_message(self, *args):
        pass


class ReleaseAssets(unittest.TestCase):
    def setUp(self):
        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Asset)
        self.server.content, self.server.each, self.server.ranges, self.server.sized = os.urandom(1 << 20), 1 << 30, True, True
        self.server.refuse, self.server.asked, self.server.silent, self.server.answers = None, [], 0, 1 << 30
        self.server.busy = 0
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        self.url = f'http://127.0.0.1:{self.server.server_port}/asset'
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        sleep = mock.patch.object(apple_aea, 'time', mock.Mock())
        sleep.start()
        self.addCleanup(sleep.stop)

    def get(self):
        self.signs = []
        self.progress = transfer.Progress(lambda *a: self.signs.append(a), 'download', 1 << 30)
        return transfer.get(self.url, self.dir / 'asset', self.progress,
                                hashlib.sha256(self.server.content).hexdigest())

    def fetched(self, asked):
        self.assertEqual(self.get().read_bytes(), self.server.content)
        self.assertEqual(self.server.asked, asked)
        self.assertEqual(self.progress.done, len(self.server.content))
        self.assertEqual([p.name for p in self.dir.iterdir()], ['asset'])

    def test_interrupted_asset_is_left_for_resume(self):
        progress = transfer.Progress(lambda *args: False, 'download', len(self.server.content))
        with self.assertRaises(InterruptedError):
            transfer.get(self.url, self.dir / 'asset', progress)
        self.assertFalse((self.dir / 'asset').exists())
        self.assertTrue((self.dir / 'asset.part').exists())
        self.assertEqual(self.get().read_bytes(), self.server.content)

    def test_a_closed_connection_is_taken_up_where_it_stopped(self):
        self.server.each = 300 << 10
        self.fetched([0, 300 << 10, 600 << 10, 900 << 10])

    def test_a_large_file_comes_over_several_connections(self):
        piece = transfer.PIECE
        self.server.content, self.server.each = os.urandom(12 * piece + 5), piece - 1   # and each is lost once
        self.assertEqual(self.get().read_bytes(), self.server.content)
        self.assertEqual(sorted(self.server.asked), sorted(n * piece + lost for n in range(13) for lost in (0, piece - 1) if n < 12 or not lost))
        self.assertEqual(self.progress.done, len(self.server.content))

    def test_a_connection_that_always_closes_soon_still_gets_there(self):
        self.server.each = (1 << 20) // (3 * apple_aea.RETRIES)
        self.assertEqual(self.get().read_bytes(), self.server.content)

    def test_a_server_that_cannot_answer_yet_is_asked_again(self):
        self.server.busy = 2
        self.fetched([0, 0, 0])

    def test_a_later_attempt_takes_up_what_an_earlier_one_left(self):
        (self.dir / 'asset.part').write_bytes(self.server.content[:4096])
        self.fetched([4096])
        # Stopped between the last byte and the check.
        (self.dir / 'asset').rename(self.dir / 'asset.part')
        self.server.asked.clear()
        self.fetched([1 << 20])

    def test_a_server_without_ranges_sends_it_again(self):
        self.server.ranges = False
        (self.dir / 'asset.part').write_bytes(self.server.content[:4096])
        self.fetched([0])

    def test_a_server_without_length_delivers_the_file(self):
        errors = []
        previous = threading.excepthook
        threading.excepthook = errors.append
        self.addCleanup(setattr, threading, 'excepthook', previous)
        self.server.ranges = self.server.sized = False
        self.fetched([0])
        self.assertEqual(errors, [])

    def test_a_part_of_another_file_is_fetched_whole(self):
        (self.dir / 'asset.part').write_bytes(bytes(4096))
        self.fetched([4096, 0])

    def test_what_does_not_match_is_not_kept(self):
        with mock.patch.object(transfer, 'digest', return_value='other'), \
                self.assertRaisesRegex(ValueError, 'SHA-256 other, expected'):
            self.get()
        self.assertEqual((self.server.asked, list(self.dir.iterdir())), ([0], []))

    def test_what_arrived_before_the_server_was_gone_is_kept(self):
        self.server.each, self.server.answers = 300 << 10, 2
        with self.assertRaisesRegex(OSError, 'Service Unavailable.*goes on after 1 MiB'):
            self.get()
        self.assertEqual((self.dir / 'asset.part').read_bytes(), self.server.content[:600 << 10])

    def test_the_error_says_what_is_missing_and_that_the_rest_is_kept(self):
        self.server.shutdown()
        self.server.server_close()
        (self.dir / 'asset.part').write_bytes(self.server.content[:4096])
        with self.assertRaisesRegex(OSError, 'asset: the download keeps failing .*refused.*try again.*goes on after 0 MiB'):
            self.get()
        self.assertEqual((self.dir / 'asset.part').stat().st_size, 4096)

    def test_a_server_that_says_nothing_yet_does_not_look_like_a_hang(self):
        self.server.silent = 2.5
        self.fetched([0])
        self.assertGreater(len(self.signs), 3)

    def test_a_refusal_is_not_repeated(self):
        self.server.refuse = 404
        with self.assertRaisesRegex(OSError, 'Not Found'):
            self.get()
        self.assertEqual(self.server.asked, [0])

    @unittest.skipUnless(os.path.exists('/dev/full'), 'needs /dev/full')
    def test_a_full_disk_is_reported_as_such(self):
        (self.dir / 'asset.part').symlink_to('/dev/full')
        with self.assertRaisesRegex(RuntimeError, 'asset: .*No space left'):
            self.get()
        self.assertEqual(self.server.asked, [0])

    # Piano: a full disk on a host without /dev/full, what the screen shows, a folder with two names.

    def test_a_disk_that_fills_up_part_way_keeps_what_fits(self):
        room = [300 << 10]

        class Full(io.FileIO):
            def write(self, data):   # as the kernel: what still fits, then ENOSPC
                if data and not room[0]:
                    raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
                count = super().write(bytes(data[:room[0]]))
                room[0] -= count
                return count
        opened = lambda path, mode='r', **options: Full(path, mode) if mode == 'ab' else open(path, mode, **options)
        with mock.patch.object(transfer, 'open', opened, create=True), self.assertRaisesRegex(RuntimeError, 'asset: .*No space left'):
            self.get()
        self.assertEqual((self.dir / 'asset.part').read_bytes(), self.server.content[:300 << 10])
        self.server.asked.clear()
        self.fetched([300 << 10])

    def test_the_screen_ends_at_the_files_size_and_never_goes_back(self):
        self.server.content, self.server.each = os.urandom(9 * transfer.PIECE + 7), transfer.PIECE // 2
        screen = shown_progress.Progress(('download',), {})   # transfer alone, before installation
        percents = []

        def show(*args):
            screen.update(*args)
            percents.append(screen.message()['percent'])
        size = len(self.server.content)
        transfer.get(self.url, self.dir / 'asset', transfer.Progress(show, 'download', size),
                     hashlib.sha256(self.server.content).hexdigest())
        step = screen.message()['steps'][-1]
        self.assertEqual((step['done_bytes'], step['total_bytes'], (self.dir / 'asset').stat().st_size), (size, size, size))
        self.assertEqual((percents, percents[-1]), (sorted(percents), 100))
        # The archives' size is an estimate until they are here: more than that does not run past the end.
        self.signs = []
        (self.dir / 'asset').unlink()
        transfer.get(self.url, self.dir / 'asset', transfer.Progress(lambda *a: self.signs.append(a), 'download', size // 2))
        self.assertEqual(max(done for _, done, _ in self.signs), size // 2)

    def test_a_file_that_is_already_there_under_another_path_is_left_alone(self):
        real, link = self.dir / 'real', self.dir / 'link'
        real.mkdir()
        link.symlink_to(real)
        (real / 'kernel').write_bytes(b'kernel')
        sums = self.dir / 'sums'
        sums.write_text(f'{hashlib.sha256(b"kernel").hexdigest()}  kernel\n')
        count = transfer.started(None, [], link, ['kernel'])
        transfer.prebuilt(link, sums, real, ['kernel'], count)
        self.assertEqual(((real / 'kernel').read_bytes(), count.done, count.total), (b'kernel', 6, 6))
        (real / 'kernel').write_bytes(b'damage')
        with self.assertRaisesRegex(ValueError, 'expected'):
            transfer.prebuilt(link, sums, real, ['kernel'], count)
        self.assertEqual((real / 'kernel').read_bytes(), b'damage')

    def test_the_releases_archives_come_from_a_folder_or_a_server_and_are_kept(self):
        sums, cache = self.dir / 'sums', self.dir / 'cache'
        sums.write_text(f'{hashlib.sha256(self.server.content).hexdigest()} *asset\n')
        source = self.url.removesuffix('/asset')
        for _ in range(2):
            reports = []
            progress = transfer.started(lambda *a: reports.append(a), [dict(bytes=10)], source, ['asset'])
            transfer.prebuilt(source, sums, cache, ['asset'], progress)
            size = len(self.server.content)
            self.assertTrue(all(total is None for _, _, total in reports[:-1]))
            self.assertEqual(reports[-1], ('download', size, size + 10))
            self.assertEqual((cache / 'asset').read_bytes(), self.server.content)
        self.assertEqual(self.server.asked, [0])
        with self.assertRaisesRegex(ValueError, 'lists no other'):
            transfer.prebuilt(self.dir, sums, cache, ['other'], transfer.Progress(None, 'download', 1))


class Response:
    def __init__(self, data, start, end, total):
        self.data, self.status = data[start:end + 1], 206
        self.headers = {'Content-Range': f'bytes {start}-{end}/{total}'}

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def read(self, size=-1):
        piece, self.data = (self.data, b'') if size < 0 else (self.data[:size], self.data[size:])
        return piece

    read1 = read


def sealed(plain, key, segment=1000, per_cluster=32):
    """PLAIN as an Apple Encrypted Archive: what apple_aea.decrypt() reads, nothing compressed. The segments of the first cluster begin
    at byte 2492."""
    def room(at):   # of the cluster that begins AT
        return [min(segment, max(0, len(plain) - at - index * segment)) for index in range(per_cluster)]
    salt, main = b's' * 32, apple_aea._hkdf(key, b's' * 32, b'AEA_AMK' + struct.pack('<I', 1), 32)
    padding = bytes(100)
    follows, body = hmac.digest(apple_aea._hkdf(main, b'', b'AEA_PAK', 80)[:32], padding, 'sha256'), padding
    for cluster in reversed(range(-(-len(plain) // (segment * per_cluster)))):
        ck = apple_aea._hkdf(main, b'', b'AEA_CK' + struct.pack('<I', cluster), 32)
        material, prk, at = apple_aea._hkdf(ck, b'', b'AEA_CHEK', 80), apple_aea._extract(b'', ck), cluster * segment * per_cluster
        headers, macs, stored = b'', follows, b''
        for index, size in enumerate(room(at)):
            data, k = plain[at:at + size], apple_aea._expand(prk, b'AEA_SK' + struct.pack('<I', index), 80)
            headers += struct.pack('<II', size, size) + hashlib.sha256(data).digest()
            data = apple_aea._ctr(k[32:64], k[64:80], data)
            macs, stored, at = macs + apple_aea._mac(k[:32], data), stored + data, at + size
        headers = apple_aea._ctr(material[32:64], material[64:80], headers)
        follows, body = apple_aea._mac(material[:32], headers, macs), headers + macs + stored + body
    rk = apple_aea._hkdf(main, b'', b'AEA_RHEK', 80)
    root = struct.pack('<QQIIBB', len(plain), 12 + 32 + 32 + 48 + 32 + len(body), segment, per_cluster, ord('e'), 2).ljust(48, b'\0')
    root = apple_aea._ctr(rk[32:64], rk[64:80], root)
    return struct.pack('<4sII', b'AEA1', 1, 0) + salt + apple_aea._mac(rk[:32], root, follows) + root + follows + body


class MemberDownload(unittest.TestCase):
    """download_member over fetch-inputs' chunked download, against an IPSW served from memory."""
    CHUNK, CHUNKS, RETRIES = 4096, 10, 3
    clock = types.SimpleNamespace(monotonic=time.monotonic, sleep=lambda seconds: time.sleep(0.01))   # no retry back-off

    def setUp(self):
        self.serve(bytes(range(256)) * (self.CHUNK * self.CHUNKS // 256 - 3))   # the last chunk short
        self.requested, self.failed, self.fail_from = [], [], None
        self.failure, self.failures = OSError('connection reset'), self.RETRIES
        self.server_sha256 = 's'
        self.faults, self.said, self.repeated = {}, [], 0   # of the tablet; the status lines; the bytes fetched again
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name)

    def serve(self, content):
        self.content = content
        archive = io.BytesIO()
        with zipfile.ZipFile(archive, 'w') as ipsw:
            ipsw.writestr('m.bin', self.content)
            self.header = ipsw.getinfo('m.bin').header_offset
        self.ipsw = archive.getvalue()
        self.data_at = self.ipsw.index(self.content)
        self.member = dict(file='m.bin', path='m.bin', bytes=len(self.content), crc32=f'{zlib.crc32(self.content):08x}',
                           sha256=hashlib.sha256(self.content).hexdigest())
        self.source = dict(url='test.ipsw', bytes=len(self.ipsw), server_sha256='s')

    def request(self, url, start=None, end=None, method='GET'):
        if method == 'HEAD':
            reply = Response(b'', 0, 0, 0)
            reply.headers = {'Content-Length': str(len(self.ipsw)), 'x-amz-meta-digest-sha256': self.server_sha256}
            return reply
        if self.data_at <= start < self.data_at + len(self.content) and 'compressed' in self.member:
            chunk = (start - self.data_at) // self.CHUNK
            if self.fail_from is not None and chunk >= self.fail_from:
                self.failed.append(chunk)
                if self.failed.count(chunk) <= self.failures:
                    raise self.failure
            self.requested.append(chunk)
        return Response(self.ipsw, start, end, len(self.ipsw))

    def download(self, callback=None, observe=None):
        self.shown = []

        def show(*sample):
            self.shown.append(sample)
            if callback:
                return callback(*sample)
        progress = transfer.Progress(show, 'download', self.member.get('compressed', self.member['bytes']))
        self.log = io.StringIO()
        # run_path returns a copy of the module's globals: patch the ones its functions see.
        with mock.patch.object(transfer, '_fetch_inputs', lambda: FETCH), contextlib.redirect_stdout(self.log), \
                mock.patch.dict(FETCH['download'].__globals__, {'request': self.request, 'CHUNK': self.CHUNK, 'time': self.clock,
                                                                 **self.faults, **(dict(download=observe) if observe else {})}), \
                mock.patch.multiple(apple_aea, RETRIES=self.RETRIES, time=self.clock):
            final = transfer.download_member(self.source, self.member, self.directory, progress,
                                             status=lambda *said: self.said.append(said))
        size = self.member.get('compressed', self.member['bytes']) + self.repeated
        self.assertEqual(self.shown[-1], ('download', size, size))
        return final

    def test_partial_range_and_stall_are_visible_before_the_first_chunk_finishes(self):
        # Resume with just the first chunk missing. The last saved chunk is short.
        (self.directory / 'm.bin.part').write_bytes(self.content)
        (self.directory / 'm.bin.part.json').write_text(json.dumps(dict(
            path='m.bin', chunk=self.CHUNK, bytes=len(self.content), start=self.data_at, done=list(range(1, self.CHUNKS)))))
        saved = len(self.content) - self.CHUNK
        request, release, samples = self.request, threading.Event(), []

        def slow(*args, **kwargs):
            response = request(*args, **kwargs)
            if len(args) < 2 or args[1] != self.data_at:
                return response

            def read(size=-1):
                if len(response.data) == self.CHUNK:
                    return response.read(512)
                if len(self.requested) == 1:
                    raise ConnectionError('retry after 512 bytes')
                release.wait(5)
                return response.read(size)
            response.read1 = read
            return response

        def show(step, done, total):
            samples.append(done)
            if samples.count(saved + 512) >= 2:
                release.set()

        self.request = slow
        self.assertEqual(self.download(show).read_bytes(), self.content)
        self.assertTrue(release.is_set(), samples)
        self.assertEqual(self.requested, [0, 0])
        self.assertEqual(samples, sorted(samples))
        self.assertLessEqual(set(samples), {0, saved, saved + 512, len(self.content)})

    def test_interrupted_report_drains_writers_before_returning(self):
        # Leave one complete chunk, and hold four workers inside their next HTTP read.
        request, readers, closed = self.request, threading.Barrier(4), []
        download = FETCH['download']
        stopping = None

        def watch(source, member, directory, jobs, arrived, stop):
            nonlocal stopping
            stopping = stop
            return download(source, member, directory, jobs, arrived, stop)

        def delayed(*args, **kwargs):
            response = request(*args, **kwargs)
            if len(args) < 2 or args[1] <= self.data_at or 'compressed' not in self.member:
                return response

            def read(size=-1):
                if len(response.data) == self.CHUNK:
                    readers.wait(5)
                    return response.read(512)
                stopping.wait(5)
                closed.append(args[1])
                return response.read(size)
            response.read1 = read
            return response

        def interrupt(step, done, total):
            if done == self.CHUNK + 4 * 512:
                return False

        self.request = delayed
        with self.assertRaises(InterruptedError):
            self.download(interrupt, watch)
        self.assertEqual(len(closed), 4)
        self.assertEqual(json.loads((self.directory / 'm.bin.part.json').read_text())['done'], [0])
        self.request, self.requested = request, []
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(sorted(self.requested), list(range(1, self.CHUNKS)))

    def test_a_short_write_leaves_only_that_chunk_to_download(self):
        write = os.pwrite
        last = self.CHUNKS - 1

        def short_write(fd, data, offset):
            if offset == last * self.CHUNK:
                data = data[:len(data) // 2]
            return write(fd, data, offset)

        with mock.patch.object(os, 'pwrite', short_write), self.assertRaisesRegex(FETCH['Failed'], 'short write'):
            self.download()
        self.assertFalse((self.directory / 'm.bin').exists())
        self.assertEqual(json.loads((self.directory / 'm.bin.part.json').read_text())['done'], list(range(last)))
        self.requested.clear()
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(self.requested, [last])

    def test_a_member_that_cannot_inflate_is_fetched_again(self):
        compressed = zlib.compress(self.content, wbits=-15)
        archive = io.BytesIO()
        with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED) as ipsw:
            ipsw.writestr('m.bin', self.content)
        self.ipsw = archive.getvalue()
        self.source['bytes'] = len(self.ipsw)
        self.data_at = self.ipsw.index(compressed)
        other = self.directory / 'other.part'
        other.write_bytes(self.content)
        (self.directory / 'm.bin.part').write_bytes(bytes(len(compressed)))
        (self.directory / 'm.bin.part.json').write_text(json.dumps(dict(
            path='m.bin', chunk=self.CHUNK, bytes=len(compressed), start=self.data_at, done=[0])))
        with self.assertRaisesRegex(FETCH['Failed'], r'm\.bin'):
            self.download()
        self.assertEqual(self.requested, [])
        self.assertEqual(list(self.directory.iterdir()), [other])
        self.assertEqual(other.read_bytes(), self.content)
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(self.requested, [0])

    def test_a_failed_download_resumes_with_the_chunks_it_lacks(self):
        self.fail_from = 6
        with self.assertRaises(FETCH['Failed']):
            self.download()
        done = set(json.loads((self.directory / 'm.bin.part.json').read_text())['done'])
        self.assertTrue(done and done <= set(range(6)))
        self.fail_from, self.requested = None, []
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(sorted(self.requested), sorted(set(range(self.CHUNKS)) - done))
        self.assertEqual(sorted(p.name for p in self.directory.iterdir()), ['m.bin'])

    def test_a_lost_chunk_is_asked_for_again_and_a_refused_one_is_not(self):
        self.fail_from, self.failures = 6, self.RETRIES - 1
        self.assertEqual(self.download().read_bytes(), self.content)
        (self.directory / 'm.bin').unlink()
        self.fail_from, self.failed = 0, []
        self.failure = urllib.error.HTTPError(self.source['url'], 403, 'Forbidden', {}, None)
        with self.assertRaisesRegex(FETCH['Failed'], 'Forbidden'):
            self.download()
        self.assertEqual(len(self.failed), len(set(self.failed)))

    def test_a_full_disk_is_reported_as_such(self):
        full = OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        with mock.patch.object(os, 'pwrite', side_effect=full), self.assertRaisesRegex(FETCH['Failed'], 'No space left'):
            self.download()
        self.assertEqual(len(self.requested), len(set(self.requested)))

    def test_a_finished_member_is_kept_and_a_damaged_one_fetched_again(self):
        final = self.directory / 'm.bin'
        final.write_bytes(self.content)
        self.download()
        self.assertEqual(self.requested, [])
        final.write_bytes(b'\xff' + self.content[1:])
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(sorted(self.requested), list(range(self.CHUNKS)))


    def test_a_resumed_member_that_fails_its_pin_starts_afresh(self):
        self.fail_from = 6
        with self.assertRaises(FETCH['Failed']):
            self.download()
        data = next(p for p in self.directory.iterdir() if not p.name.endswith('.json'))
        raw = bytearray(data.read_bytes())
        raw[self.data_at] ^= 0xff
        data.write_bytes(bytes(raw))
        self.fail_from = None
        with self.assertRaises((FETCH['Failed'], ValueError)):   # the ZIP's CRC-32 catches it first, the pin otherwise
            self.download()
        self.requested = []
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(sorted(self.requested), list(range(self.CHUNKS)))

    def test_a_whole_member_that_is_not_the_pinned_one_is_not_kept(self):
        self.member['sha256'] = '0' * 64
        with self.assertRaisesRegex(ValueError, 'm.bin: SHA-256 .*, pinned 0000'):
            self.download()
        self.assertEqual(list(self.directory.iterdir()), [])

    # Piano: a member's place comes from the server.

    def test_a_member_is_found_in_the_servers_file_and_only_in_the_pinned_one(self):
        self.download()
        self.assertEqual((self.member['header'], self.member['method'], self.member['compressed']), (self.header, 0, len(self.content)))
        for change in (dict(source=dict(self.source, server_sha256='other')), dict(member=dict(self.member, crc32='00000000'))):
            for name, value in change.items():
                setattr(self, name, value)
            self.source.pop('entries', None)
            self.member.pop('compressed', None)
            (self.directory / 'm.bin').unlink(missing_ok=True)
            with self.subTest(change=list(change)), self.assertRaisesRegex(FETCH['Failed'], 'another file|the pin is'):
                self.download()
            self.source['server_sha256'] = 's'

    def test_an_installation_takes_the_pinned_members_and_shows_all_their_bytes(self):
        pinned, members = transfer.apple_members('26C60')
        self.assertEqual(set(members), set(transfer.ASSEMBLY))
        self.assertTrue(pinned['url'].endswith('_26C60_Restore.ipsw'))
        mirror, cache = self.directory / 'mirror', self.directory / 'cache'
        (mirror / 'keys').mkdir(parents=True)
        for component, member in members.items():
            data = component.encode()
            (mirror / member['file']).write_bytes(data)
            member.update(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
            if member.get('plain'):
                (mirror / 'keys' / (member['file'] + '.fcs.pem')).write_bytes(b'pem of ' + data)
        for attempt in range(2):
            count = transfer.started(None, members.values(), 'https://release.example', ['kernel'])
            self.assertEqual(count.total, transfer.PREBUILT + sum(m['bytes'] for m in members.values()))
            with mock.patch.object(apple_aea, 'metadata', lambda path: (0, b'', path)), \
                    mock.patch.object(apple_aea, 'archive_key', lambda values, pem: pem):
                images, encrypted = transfer.apple_images(pinned, members, cache, count, mirror)
            self.assertEqual(count.done, count.total - transfer.PREBUILT)
            self.assertEqual({(m['component'], key) for m, _, key, _ in encrypted},
                             {(c, b'pem of ' + c.encode()) for c in (('OS', 'Cryptex1,SystemOS') if not attempt else ('OS',))})
            self.assertIsNone(images['OS'])
            # The assembly decrypted the cryptex and failed later: the next attempt has its plain image and needs no archive.
            member = members['Cryptex1,SystemOS']
            images['Cryptex1,SystemOS'].write_bytes(b'plain')
            (cache / member['file']).unlink(missing_ok=True)
            member.update(plain_bytes=5, plain_sha256=hashlib.sha256(b'plain').hexdigest())


class MemberPieces(MemberDownload):
    """The same with the digests of the member's pieces in its pin, and a tablet that changes what it was given."""

    def setUp(self):
        super().setUp()
        self.member['pieces'] = self.digests(self.content)
        self.asked = []   # for the test of the memory (W-523): how many pieces had been fetched
        suspect = mock.patch.object(memory_check, 'suspect', lambda: self.asked.append(len(self.requested)))
        suspect.start()
        self.addCleanup(suspect.stop)

    def digests(self, stored):
        return [hashlib.sha256(stored[at:at + self.CHUNK]).hexdigest()[:32] for at in range(0, len(stored), self.CHUNK)]

    def change(self, chunk, first=0, last=None):
        """The storage changes bytes FIRST to LAST of CHUNK in the part."""
        path = self.directory / 'm.bin.part'
        data = bytearray(path.read_bytes())
        start = chunk * self.CHUNK
        for at in range(start + first, min(len(data), start + (self.CHUNK if last is None else last + 1))):
            data[at] ^= 0x55
        path.write_bytes(data)

    def storage(self, *chunks):
        """The storage changes the chunk CHUNKS[0] before the check of the whole, and CHUNKS[N] before the Nth look at the pieces after the
        first."""
        finish, read_back, looks = FETCH['finish'], FETCH['read_back'], iter((None, *chunks[1:]))

        def whole(*args):
            self.change(chunks[0])
            return finish(*args)

        def pieces(*args):
            if (chunk := next(looks, None)) is not None:
                self.change(chunk)
            return read_back(*args)
        self.faults = dict(finish=whole, read_back=pieces)

    def state(self):
        return json.loads((self.directory / 'm.bin.part.json').read_text())

    # As without the digests, but nothing is thrown away.

    def test_a_member_that_cannot_inflate_is_fetched_again(self):
        compressed = zlib.compress(self.content, wbits=-15)
        archive = io.BytesIO()
        with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED) as ipsw:
            ipsw.writestr('m.bin', self.content)
        self.ipsw = archive.getvalue()
        self.source['bytes'], self.data_at = len(self.ipsw), self.ipsw.index(compressed)
        self.member['pieces'], self.repeated = self.digests(compressed), len(compressed)
        (self.directory / 'm.bin.part').write_bytes(bytes(len(compressed)))
        (self.directory / 'm.bin.part.json').write_text(json.dumps(dict(
            path='m.bin', chunk=self.CHUNK, bytes=len(compressed), start=self.data_at, done=[0])))
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(self.requested, [0])
        self.assertEqual([p.name for p in self.directory.iterdir()], ['m.bin'])
        self.assertIn('1 pages of 4 KiB: 1 wrong as a whole, 1 blank', self.log.getvalue())

    def test_a_resumed_member_that_fails_its_pin_starts_afresh(self):
        self.fail_from = 6
        with self.assertRaises(FETCH['Failed']):
            self.download()
        self.change(self.state()['done'][0], 7, 7)
        lacks = set(range(self.CHUNKS)) - set(self.state()['done'])
        again, self.fail_from, self.requested, self.repeated = self.state()['done'][0], None, [], self.CHUNK
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(sorted(self.requested), sorted(lacks | {again}))

    # What a tablet does to the bytes.

    def test_a_piece_that_arrives_wrong_is_never_written(self):
        request, spoilt, written, write = self.request, [], [], os.pwrite

        def corrupt(*args, **kwargs):
            response = request(*args, **kwargs)
            if len(args) > 1 and args[1] == self.data_at + 3 * self.CHUNK and 'compressed' in self.member and len(spoilt) < 2:
                spoilt.append(True)
                response.data = response.data[:100] + bytes([response.data[100] ^ 4]) + response.data[101:]
            return response
        self.request = corrupt
        with mock.patch.object(os, 'pwrite', lambda fd, data, at: written.append(bytes(data)) or write(fd, data, at)):
            self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(sorted(self.requested), sorted([*range(self.CHUNKS), 3, 3]))
        self.assertEqual(b''.join(sorted(written)), b''.join(sorted(self.content[at:at + self.CHUNK]
                                                                   for at in range(0, len(self.content), self.CHUNK))))
        log = self.log.getvalue()
        self.assertEqual(log.count('PIECE m.bin 3: wrong on arrival'), 2)
        self.assertIn('PIECE m.bin 3: right now; on arrival 1 bytes (1 bits) from 100 to 100 of 4096, in 1 pages of 4 KiB: '
                      '0 wrong as a whole, 0 blank', log)
        self.assertEqual(self.said, [])
        self.assertEqual(len(self.asked), 1)   # once the wrong ones are let go

    def test_a_piece_that_never_arrives_right_ends_with_plain_words(self):
        self.member['pieces'][3] = '0' * 32
        with self.assertRaisesRegex(FETCH['Failed'], '不断返回错误的数据（m.bin）.*keeps returning wrong data'):
            self.download()
        self.assertEqual(self.requested.count(3), self.RETRIES)
        self.assertNotIn(3, self.state()['done'])
        self.assertEqual(len(self.asked), 1)

    def test_a_page_the_storage_changes_costs_its_piece_and_no_more(self):
        for changed in ((4,), (4, 4), (4, 4, 4, 4, 4, 4, 4), (9, 9)):
            with self.subTest(changed=changed):
                (self.directory / 'm.bin').unlink(missing_ok=True)
                self.requested, self.said, self.asked = [], [], []
                self.storage(*changed)
                sizes = [len(self.content[chunk * self.CHUNK:(chunk + 1) * self.CHUNK]) for chunk in changed]
                self.repeated = sum(sizes)
                self.assertEqual(self.download().read_bytes(), self.content)
                self.assertEqual(self.requested[self.CHUNKS:], list(changed))
                self.assertEqual(sorted(set(self.asked)), list(range(self.CHUNKS, self.CHUNKS + len(changed))))   # each time before fetching again
                done = [sample[1] for sample in self.shown]
                self.assertEqual(done, sorted(done))   # what the screen shows never goes back
                self.assertEqual(self.said[-1], ('again', self.repeated, self.repeated, 'bytes'))
                log = self.log.getvalue()
                for chunk, size in zip(changed, sizes):
                    self.assertIn(f'PIECE m.bin {chunk}: wrong when read back from the storage', log)
                    self.assertRegex(log, rf'PIECE m\.bin {chunk}: right now; on the storage {size} bytes .* from 0 to {size - 1} of '
                                          rf'{size}, in 1 pages of 4 KiB: 1 wrong as a whole, 0 blank')
                self.assertEqual([p.name for p in self.directory.iterdir()], ['m.bin'])

    def test_a_storage_that_goes_on_changing_pages_loses_nothing_that_is_right(self):
        rounds = memory_check.ROUNDS
        self.storage(*[4] * 2 * rounds)
        with self.assertRaisesRegex(ValueError, '不断返回错误的数据.*重试.*keeps returning wrong data.*Try again') as caught:
            self.download()
        self.assertLess(len(str(caught.exception)), 420)   # setup_server.MAX_ERROR_DETAIL
        self.assertEqual(self.requested[self.CHUNKS:], [4] * rounds)
        self.assertIn('PIECE m.bin 4: right now; on the storage 4096 bytes', self.log.getvalue())
        self.faults, self.requested, self.repeated = {}, [], self.CHUNK
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(self.requested, [4])

    def test_a_whole_that_never_passes_memory_right_is_right_by_its_pieces(self):
        """11 GB with a wrong byte in each GB: the digest of the whole never comes out, and that of each piece does, sooner or later."""
        finish, read_back, looks = FETCH['finish'], FETCH['digest128'], {}

        def whole(member, part, final, blocks):
            return finish(member, part, final, lambda path: iter([b'?' + self.content[1:]]))

        def piece(data):
            right = read_back(data)
            looks[right] = looks.get(right, 0) + 1
            return right if looks[right] not in (1, 3) else '0' * 32   # of each piece: on arrival, and read back from the storage
        self.faults = dict(finish=whole, digest128=piece)
        with mock.patch.object(self, 'assertEqual'):   # of the bytes fetched again, which are as chance has it
            final = self.download()
        self.assertEqual(final.read_bytes(), self.content)
        self.assertLess(len(self.requested), 3 * self.CHUNKS)

    def test_bytes_that_were_wrong_in_memory_only_cost_nothing(self):
        def cached(path):
            data = bytearray(Path(path).read_bytes())
            data[5000] ^= 1
            yield bytes(data)
        self.faults = dict(cached_blocks=cached)
        with mock.patch.dict(FETCH['finish'].__globals__, self.faults), \
                mock.patch.object(FETCH['finish'], '__defaults__', (cached,)):
            self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(sorted(self.requested), list(range(self.CHUNKS)))
        self.assertIn('PIECE m.bin: all right on the storage, the wrong bytes were in memory only', self.log.getvalue())

    def test_a_finished_member_is_kept_and_a_damaged_one_fetched_again(self):
        final = self.directory / 'm.bin'
        final.write_bytes(self.content)
        self.download()
        self.assertEqual((self.requested, self.asked), ([], []))
        final.write_bytes(b'\xff' + self.content[1:])   # it was whole, and the storage changed it later
        self.repeated = self.CHUNK
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(self.requested, [0])
        final.write_bytes(self.content[1:])   # another size: not this member
        self.requested, self.repeated = [], 0
        self.assertEqual(self.download().read_bytes(), self.content)
        self.assertEqual(sorted(self.requested), list(range(self.CHUNKS)))

    def test_digests_of_another_layout_change_nothing(self):
        self.member['pieces'].pop()
        self.storage(4)
        with self.assertRaisesRegex(FETCH['Failed'], 'CRC-32 .*removed, run again'):
            self.download()
        self.assertEqual(list(self.directory.iterdir()), [])

    def test_the_installer_has_the_digests_of_this_macos(self):
        _, members = transfer.apple_members(macos_release.build())
        for component in transfer.ASSEMBLY:
            member = members[component]
            pieces = member.get('pieces', [])
            self.assertEqual(len(pieces), -(-member['bytes'] // FETCH['CHUNK']) if member['file'].endswith('.aea') else 0, component)
        self.assertFalse(any('pieces' in member for member in FETCH['pins']()['26C60']['members']))

    def test_the_log_tells_damage_apart_and_shows_no_byte(self):
        right = bytes(range(1, 256)) * 64 + b'\x01' * 64   # four pages
        self.assertEqual(len(right), 4 * 4096)
        blank = right[:4096] + bytes(4096) + right[8192:]
        bits = sum(byte.bit_count() for byte in right[4096:8192])
        self.assertEqual(FETCH['difference'](blank, right), f'4096 bytes ({bits} bits) from 4096 to 8191 of 16384, in 1 pages of 4 KiB: '
                                                            '1 wrong as a whole, 1 blank')
        cells = bytearray(right)
        cells[10] ^= 1
        cells[9000] ^= 0x80
        self.assertEqual(FETCH['difference'](bytes(cells), right), '2 bytes (2 bits) from 10 to 9000 of 16384, in 2 pages of 4 KiB: '
                                                                   '0 wrong as a whole, 0 blank')
        self.assertIn('read again, they were right', FETCH['difference'](right, right))

    # What is wrong only when it is decrypted (W-523). On this host without the cipher, which a Mac does not have.

    def decrypt(self, bad=(), forget=lambda archive: None, pieces=True, plain=None, storage=lambda: None, before=None):
        """assembly.decrypt() of the finished archive, which has the bytes BAD wrong. FORGET(archive) is done whenever its pages are
        dropped, STORAGE() whenever those of the disk are. BEFORE: what the disk holds already. self.put: where a segment was written."""
        plain = plain or bytes(range(1, 252)) * 150
        key, self.disk = b'k' * 32, self.directory / 'disk'
        with mock.patch.multiple(apple_aea, _ctr=lambda key, iv, data: data, _Lzfse=lambda: None):
            self.serve(sealed(plain, key))
            self.member.update(file='m.aea', plain='m.dmg', plain_bytes=len(plain), plain_sha256=hashlib.sha256(plain).hexdigest())
            if pieces:
                self.member['pieces'] = self.digests(self.content)
            archive, self.dropped = self.directory / 'm.aea', []
            archive.write_bytes(self.content)
            self.spoil(archive, bad)
            self.disk.write_bytes(bytes(600) if before is None else bytes(512) + before)
            self.put, write = [], apple_aea._write

            def forget_pages(fd):
                if archive.exists() and os.fstat(fd).st_ino == archive.stat().st_ino:   # not the part
                    self.dropped.append(True)
                    forget(archive)
                elif os.fstat(fd).st_ino == self.disk.stat().st_ino:
                    storage()
            self.log = io.StringIO()
            with mock.patch.object(transfer, '_fetch_inputs', lambda: FETCH), contextlib.redirect_stdout(self.log), \
                    mock.patch.dict(FETCH['download'].__globals__, {'request': self.request, 'CHUNK': self.CHUNK, 'time': self.clock}), \
                    mock.patch.multiple(apple_aea, RETRIES=self.RETRIES, time=self.clock, forget_pages=forget_pages,
                                        _write=lambda fd, data, at: self.put.append((at - 512) // 1000) or write(fd, data, at)):
                assembly.decrypt(self.source, self.member, archive, key, self.disk, 512, transfer.Progress(None, 'assemble', len(plain)),
                                 kept=before is not None)
        self.assertEqual(self.disk.read_bytes()[512:], plain)
        self.assertEqual(archive.read_bytes(), self.content)
        self.assertEqual({path.name for path in self.directory.iterdir()}, {'m.aea', 'disk'})

    @staticmethod
    def spoil(path, places):
        with open(path, 'r+b') as out:
            for at in places:
                byte = os.pread(out.fileno(), 1, at)[0]
                os.pwrite(out.fileno(), bytes([byte ^ 1]), at)

    def test_a_right_archive_is_read_once(self):
        with mock.patch.dict(FETCH['reread'].__globals__, {'difference': None}):
            self.decrypt()
        self.assertEqual((self.dropped, self.requested, self.asked, self.log.getvalue()), ([], [], [], ''))

    def test_a_segment_that_was_wrong_in_memory_only_is_read_again(self):
        bad = [9000, 21000, 21001]
        self.decrypt(bad, lambda archive: archive.read_bytes() == self.content or self.spoil(archive, bad))
        self.assertEqual(self.requested, [])
        self.assertIn(self.asked, ([0], [0, 0]))   # two segments; the first one read again may put both right before the other is read
        self.assertRegex(self.log.getvalue(), r'READ m\.aea \d+: wrong; from the storage now, try 1: 1 bytes \(1 bits\)')

    def test_a_segment_that_is_wrong_on_the_storage_costs_its_piece_and_no_more(self):
        across = 2 * self.CHUNK   # in one segment, which lies in two pieces
        for bad, fetched in (([9000], [2]), ([9000, 37000], [2, 9]), ([across - 1, across], [1, 2])):
            with self.subTest(bad=bad):
                self.requested = []
                self.decrypt(bad)
                self.assertEqual(sorted(self.requested), fetched)
                log = self.log.getvalue()
                self.assertIn('try 1: the same again', log)
                self.assertIn('wrong on the storage after it was right', log)
                self.assertRegex(log, r'try 2: [12] bytes')

    def test_a_segment_that_stays_wrong_ends_with_plain_words(self):
        for pieces, fetched in ((True, memory_check.ROUNDS - 2), (False, 0)):
            with self.subTest(pieces=pieces):
                self.requested = []
                self.member.pop('pieces', None)
                with self.assertRaisesRegex(FETCH['Failed'], '不断返回错误的数据.*重试.*keeps returning wrong data.*Try again') as caught:
                    self.decrypt([9000], lambda archive: archive.read_bytes() == self.content and self.spoil(archive, [9000]), pieces)
                self.assertLess(len(str(caught.exception)), 420)   # setup_server.MAX_ERROR_DETAIL
                self.assertEqual(self.requested, [2] * fetched)
                self.assertTrue((self.directory / 'm.aea').exists())   # for the next attempt

    def test_a_header_that_reads_wrong_is_read_again(self):
        for at in (50, 200, 2400):   # the root's, the first cluster's digests and its MACs
            with self.subTest(at=at):
                self.decrypt([at], lambda archive: archive.read_bytes() == self.content or self.spoil(archive, [at]))
                self.assertEqual(self.requested, [])
                self.assertIn('wrong; from the storage now, try 1', self.log.getvalue())

    # What is wrong once it is written (W-532): the segments are 1000 bytes long, 38 of them.

    def lose(self, *rounds):
        """STORAGE for decrypt(): before each look at the disk, one byte in every segment ROUNDS names next is not what was written."""
        left = iter(rounds)
        return lambda: self.spoil(self.disk, [512 + 1000 * segment + 64 for segment in next(left, ())])

    def test_the_segments_the_storage_gives_back_wrong_are_written_again_alone(self):
        everything = list(range(38))
        for rounds in ([], [[7]], [[0, 7, 37], [7]], [everything, everything[1:], everything[2:]], [[7]] * 10):
            with self.subTest(rounds=len(rounds)):
                self.decrypt(storage=self.lose(*rounds))
                self.assertEqual(sorted(self.put), sorted(everything + sum(rounds, [])))
                self.assertEqual(self.log.getvalue().count('WRITTEN m.dmg '), sum(map(len, rounds)))
                self.assertEqual(len(self.asked) > 0, bool(rounds))
                self.assertEqual(self.requested, [])
        self.assertIn('WRITTEN m.dmg 7000: wrong; from the storage 1 bytes (1 bits) from 64 to 64 of 1000', self.log.getvalue())

    def test_it_ends_for_want_of_progress_and_not_for_the_number_of_rounds(self):
        rounds = memory_check.ROUNDS
        slow = [list(range(38 - n // 15)) for n in range(15 * 38)]   # one more is right every fifteen rounds
        self.decrypt(storage=self.lose(*slow))
        self.assertEqual(len(self.put), 38 + sum(map(len, slow)))
        with self.assertRaisesRegex(ValueError, '不断返回错误的数据（m）.*重试.*keeps returning wrong data.*Try again') as caught:
            self.decrypt(storage=self.lose([3, 7], *[[7]] * 100))
        self.assertLess(len(str(caught.exception)), 420)   # setup_server.MAX_ERROR_DETAIL
        self.assertEqual(self.put.count(7), rounds + 2)
        self.assertEqual(self.put.count(3), 2)

    def test_an_image_that_is_there_is_only_checked(self):
        plain = bytes(range(1, 252)) * 150
        self.decrypt(before=plain)
        self.assertEqual((self.put, self.asked), ([], []))
        self.decrypt(before=plain[:9000] + b'?' + plain[9001:20000])   # another byte, and the end is missing
        self.assertEqual(sorted(self.put), [9, *range(20, 38)])
        self.assertEqual(self.asked, [])   # that is no fault of the tablet

    def test_zeros_are_written_over_what_was_there(self):
        self.decrypt(plain=bytes(5000) + b'end', before=b'x' * 5003)


class WrittenImages(unittest.TestCase):
    """assembly.Making.members() again, after something behind it failed (W-517, W-532)."""

    def test_the_next_attempt_writes_the_image_again_and_downloads_nothing(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            mirror, disk, scratch, kept = (root / name for name in ('mirror', 'disk', 'scratch', 'kept'))
            (mirror / 'keys').mkdir(parents=True)
            kept.mkdir()
            disk.touch()
            pinned, members = transfer.apple_members('26C60')
            for component, member in members.items():
                data = component.encode()
                (mirror / member['file']).write_bytes(data)
                member.update(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
                if member.get('plain'):
                    (mirror / 'keys' / (member['file'] + '.fcs.pem')).write_bytes(b'pem')
                    member.update(plain_bytes=6 + len(data), plain_sha256=hashlib.sha256(b'plain ' + data).hexdigest())
            making = assembly.Making.__new__(assembly.Making)
            making.release = types.SimpleNamespace(progress=None, source='https://release.example', names=['kernel'], archive_sizes=None,
                                                   mirror=mirror, status=lambda *a: None)
            making.settings, making.source, making.pins, making.kept = None, pinned, members, kept
            written = []

            def decrypt(archive, target, key, offset, progress, workers, reread, differs, kept):
                data = b'plain ' + archive.read_bytes()
                written.append((archive.name, kept))
                with apple_aea._open_output(target) as out:
                    out.seek(offset)
                    out.write(data)
                return len(data)

            with mock.patch.multiple(assembly, archives=mock.DEFAULT, prefetch_uefi=mock.DEFAULT, unpacked=mock.DEFAULT, apple_trust=mock.DEFAULT), \
                    mock.patch.multiple(apple_aea, metadata=lambda path: (0, b'', path), archive_key=lambda values, pem: pem, decrypt=decrypt):
                making.fetch(scratch)
                for member in members.values():
                    (mirror / member['file']).unlink()   # nothing can be fetched any more
                for _ in range(2):
                    images = making.members(scratch, disk, 512, 1 << 20)
                    self.assertEqual(disk.read_bytes()[512:], b'plain OS')
                    self.assertEqual(images['Cryptex1,SystemOS'].read_bytes(), b'plain Cryptex1,SystemOS')
                    self.assertEqual((kept / 'kernelcache').read_bytes(), b'KernelCache')
                    disk.write_bytes(b'')
                # A cryptex image that is there is only checked; were it found wrong, its archive is there too.
                self.assertEqual(written, [(members[name]['file'], again and name != 'OS') for again in (False, True)
                                           for name in transfer.ASSEMBLY if members[name].get('plain')])
                images['Cryptex1,SystemOS'].write_bytes(b'spoilt')
                making.fetch(scratch)
                self.assertIn('Cryptex1,SystemOS', [member['component'] for member, *_ in making.encrypted])


class Preflight(unittest.TestCase):
    def test_an_environment_without_its_cryptography_stops_at_the_check(self):
        with mock.patch.dict(sys.modules, {'cryptography': None}), self.assertRaises(ImportError):
            transfer.preflight()


class ChinaMirrorAndUsbOffline(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        sleep = mock.patch.object(apple_aea, 'time', mock.Mock())
        sleep.start()
        self.addCleanup(sleep.stop)
        self.content = b'verified-prebuilt-archive-' * 2048
        self.sha256 = hashlib.sha256(self.content).hexdigest()
        env_patch = mock.patch.dict(os.environ, {k: '' for k in transfer.PROXY_ENVS}, clear=False)
        env_patch.start()
        self.addCleanup(env_patch.stop)
        for k in transfer.PROXY_ENVS:
            os.environ.pop(k, None)
        transfer.reset_sticky_mirrors()
        self.addCleanup(transfer.reset_sticky_mirrors)

    @staticmethod
    def _reply(data, start=0, status=206):
        end = len(data) - 1
        resp = Response(data, start, end, len(data))
        resp.status = status
        return resp

    def test_zero_proxy_github_falls_back_to_mirrors_and_rejects_corrupt_mirror_bytes(self):
        seen = []
        timeouts = []
        corrupt = b'tampered-by-bad-mirror!' * 2048

        def fake_urlopen(request, timeout=120):
            url = request.full_url
            seen.append(url)
            timeouts.append(timeout)
            asked = request.headers.get('Range') or request.headers.get('range') or 'bytes=0-1000000'
            start = int(asked.removeprefix('bytes=').split('-')[0])
            if url.startswith('https://github.com/'):
                raise urllib.error.URLError(ConnectionResetError(104, 'Connection reset by peer'))
            if url.startswith('https://ghfast.top/'):
                return self._reply(corrupt, start=start)
            if url.startswith('https://gh-proxy.com/'):
                return self._reply(self.content, start=start)
            raise AssertionError(f'unexpected URL {url}')

        progress = transfer.Progress(None, 'download', len(self.content))
        dest = self.dir / 'piano-prebuilt-kernel.tar.zst'
        url = 'https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.1.0/piano-prebuilt-kernel.tar.zst'
        with mock.patch.object(urllib.request, 'urlopen', fake_urlopen):
            out = transfer.get(url, dest, progress, self.sha256)
        self.assertEqual(out.read_bytes(), self.content)
        self.assertEqual(progress.done, len(self.content))
        # Direct GitHub probed fast (1 try at DIRECT_PROBE_TIMEOUT=5s when no proxy is set), first mirror rejected on SHA-256 mismatch, second mirror succeeded.
        self.assertEqual([u.split('/https://')[0] for u in seen],
                         [url, 'https://ghfast.top', 'https://gh-proxy.com'])
        self.assertEqual(timeouts[:1], [transfer.DIRECT_PROBE_TIMEOUT])

        # If every mirror serves corrupt bytes, SHA-256 check strictly rejects and leaves no destination file.
        dest2 = self.dir / 'corrupt-all.tar.zst'
        with mock.patch.object(urllib.request, 'urlopen', lambda req, timeout=120: self._reply(corrupt)), \
                self.assertRaisesRegex(ValueError, 'SHA-256 .*, expected'):
            transfer.get('https://raw.githubusercontent.com/org/repo/main/blob.bin', dest2,
                         transfer.Progress(None, 'download', len(corrupt)), self.sha256)
        self.assertFalse(dest2.exists())
        self.assertFalse(dest2.with_name(dest2.name + '.part').exists())

    def test_mirrors_fallback_when_proxy_broken_and_disabled_without_sha256_or_on_404_or_interrupt(self):
        url = 'https://github.com/org/repo/releases/download/v1.1.0/piano-prebuilt-setup.tar.zst'
        # 1) Proxy configured -> origin is tried via proxy first, and if proxy is broken, falls back directly (bypassing dead proxy) to domestic mirrors!
        with mock.patch.dict(os.environ, {'https_proxy': 'http://127.0.0.1:9'}):
            self.assertEqual(transfer.mirror_urls(url, allow_mirrors=True),
                             [url, *(f'{p.rstrip("/")}/{url}' for p in transfer.GITHUB_MIRRORS)])
            direct_calls = []

            class FakeDirectOpener:
                def open(self_inner, req, timeout=120):
                    direct_calls.append(req.full_url)
                    return self._reply(self.content)

            with mock.patch.object(urllib.request, 'urlopen', side_effect=ConnectionRefusedError('dead proxy')), \
                    mock.patch.object(urllib.request, 'build_opener', return_value=FakeDirectOpener()):
                out = transfer.get(url, self.dir / 'from-mirror-after-dead-proxy.tar.zst',
                                   transfer.Progress(None, 'download', len(self.content)), self.sha256)
            self.assertEqual(out.read_bytes(), self.content)
            self.assertEqual(direct_calls, [f'{transfer.GITHUB_MIRRORS[0]}/{url}'])
        # 2) Unpinned download (no sha256) -> never routed through third-party mirrors.
        self.assertEqual(transfer.mirror_urls(url, allow_mirrors=False), [url])
        # 3) Direct 404 Not Found -> fails immediately without asking mirrors.
        asked = []

        def not_found(req, timeout=120):
            asked.append(req.full_url)
            raise urllib.error.HTTPError(req.full_url, 404, 'Not Found', {}, None)

        with mock.patch.object(urllib.request, 'urlopen', not_found), self.assertRaisesRegex(OSError, 'Not Found'):
            transfer.get(url, self.dir / 'missing.tar.zst', transfer.Progress(None, 'download', 100), self.sha256)
        self.assertEqual(asked, [url])

        # 4) User cancel (InterruptedError) stops immediately without trying mirrors.
        asked.clear()
        with mock.patch.object(urllib.request, 'urlopen', lambda req, timeout=120: (asked.append(req.full_url), self._reply(self.content))[1]), \
                self.assertRaises(InterruptedError):
            transfer.get(url, self.dir / 'cancel.tar.zst', transfer.Progress(lambda *a: False, 'download', len(self.content)), self.sha256)
        self.assertEqual(asked, [url])

    def test_sticky_mirror_preference_skips_repeated_origin_timeouts_for_raw_github_fetches(self):
        blobs = [f'uefi-module-{i}-'.encode() * 64 for i in range(4)]
        digests = [hashlib.sha256(b).hexdigest() for b in blobs]
        urls = [f'https://raw.githubusercontent.com/org/uefi/main/Mod{i}.efi' for i in range(4)]
        by_url = dict(zip(urls, blobs))
        seen = []

        def fake_urlopen(request, timeout=120):
            u = request.full_url
            seen.append(u)
            if u.startswith('https://raw.githubusercontent.com/'):
                raise TimeoutError('simulated zero-proxy raw.githubusercontent.com timeout')
            if u.startswith('https://ghfast.top/'):
                inner = u[len('https://ghfast.top/'):]
                return self._reply(by_url[inner])
            raise AssertionError(f'unexpected URL {u}')

        with mock.patch.object(urllib.request, 'urlopen', fake_urlopen):
            for idx, (u, sha, body) in enumerate(zip(urls, digests, blobs)):
                out = transfer.get(u, self.dir / f'mod-{idx}.efi', transfer.Progress(None, 'download', len(body)), sha)
                self.assertEqual(out.read_bytes(), body)

        # Only the very first fetch probed raw.githubusercontent.com; fetches 2..4 went straight to ghfast.top!
        direct_probes = [u for u in seen if u.startswith('https://raw.githubusercontent.com/')]
        mirror_hits = [u for u in seen if u.startswith('https://ghfast.top/')]
        self.assertEqual(direct_probes, [urls[0]])
        self.assertEqual(mirror_hits, [f'https://ghfast.top/{u}' for u in urls])
        self.assertEqual(transfer.mirror_urls(urls[1], allow_mirrors=True)[0], f'https://ghfast.top/{urls[1]}')
        self.assertEqual(transfer.mirror_urls(urls[1], allow_mirrors=True)[-1], urls[1])
        # Unverified fetches still never use mirrors even when sticky mirror is set.
        self.assertEqual(transfer.mirror_urls(urls[1], allow_mirrors=False), [urls[1]])
        # Resetting sticky mirrors restores origin-first order.
        transfer.reset_sticky_mirrors()
        self.assertEqual(transfer.mirror_urls(urls[1], allow_mirrors=True)[0], urls[1])

    def test_a_file_at_a_commit_also_comes_from_jsdelivr_and_a_dead_mirror_is_replaced(self):
        """W-469: GitHub and its three mirrors all reset the connection; a branch never comes from jsDelivr, which may hold an old one."""
        commit = '31545f9392d5f5c2acae14cec2fa3a0aa1de51d4'
        urls = [f'https://raw.githubusercontent.com/org/uefi/{commit}/Drv/Mod {i}.efi'.replace(' ', '%20') for i in range(3)]
        jsdelivr = [f'https://fastly.jsdelivr.net/gh/org/uefi@{commit}/Drv/Mod%20{i}.efi' for i in range(3)]
        self.assertIn(jsdelivr[0], transfer.mirror_urls(urls[0], allow_mirrors=True))
        for other in (urls[0].replace(commit, 'main'), 'https://github.com/org/uefi/releases/download/v1/x.zst'):
            self.assertFalse([u for u in transfer.mirror_urls(other, allow_mirrors=True) if 'jsdelivr' in u])
        seen, alive = [], ['https://ghfast.top/']

        def fake_urlopen(request, timeout=120):
            seen.append(request.full_url)
            if not request.full_url.startswith(tuple(alive)):
                raise urllib.error.URLError(ConnectionResetError(104, 'Connection reset by peer'))
            return self._reply(self.content)

        with mock.patch.object(urllib.request, 'urlopen', fake_urlopen):
            for i, url in enumerate(urls):
                transfer.get(url, self.dir / f'm{i}', transfer.Progress(None, 'download', len(self.content)), self.sha256)
                alive[:] = ['https://fastly.jsdelivr.net/']   # the mirror that served the first file is gone
        self.assertEqual(seen[:2], [urls[0], f'https://ghfast.top/{urls[0]}'])
        self.assertEqual(seen[-2:], jsdelivr[1:], 'the third file must go straight to the route that brought the second')

    def test_usb_offline_cache_excludes_internal_ufs_mounts_ro_and_verifies_sha256(self):
        sysfs = self.dir / 'sys_block'
        dev_dir = self.dir / 'dev'
        usb_store = self.dir / 'usb_fs'
        devices_root = self.dir / 'devices'
        sysfs.mkdir()
        dev_dir.mkdir()
        (usb_store / 'old-release').mkdir(parents=True)
        (usb_store / 'v1.1.0').mkdir(parents=True)

        # Internal UFS LUN 0 ($DISK -> sda, sda1) and LUN 4 (sde under ufshc) MUST be excluded; USB stick sdg -> sdg1 included.
        ufs_lun0 = devices_root / 'platform/soc@0/1d84000.ufshc/host0/block/sda'
        ufs_lun4 = devices_root / 'platform/soc@0/1d84000.ufshc/host0/block/sde'
        usb_disk = devices_root / 'platform/soc@0/a600000.usb/usb1/1-1/block/sdg'
        for path in (ufs_lun0 / 'sda1', ufs_lun4, usb_disk / 'sdg1'):
            path.mkdir(parents=True)
            (path / 'size').write_text('204800\n')
        (ufs_lun0 / 'size').write_text('124552192\n')
        (usb_disk / 'size').write_text('62914560\n')

        (sysfs / 'sda').symlink_to(ufs_lun0)
        (sysfs / 'sda1').symlink_to(ufs_lun0 / 'sda1')
        (sysfs / 'sde').symlink_to(ufs_lun4)
        (sysfs / 'sdg').symlink_to(usb_disk)
        (sysfs / 'sdg1').symlink_to(usb_disk / 'sdg1')
        for name in ('sda', 'sda1', 'sde', 'sdg', 'sdg1'):
            (dev_dir / name).write_bytes(b'')
        internal_link = self.dir / 'internal'
        internal_link.symlink_to(dev_dir / 'sda')

        name = 'piano-prebuilt-kernel.tar.zst'
        wrong_bytes = b'old-release-kernel-archive'
        (usb_store / 'old-release' / name).write_bytes(wrong_bytes)
        (usb_store / 'old-release' / 'PREBUILT-SHA256SUMS').write_text(
            f'{hashlib.sha256(wrong_bytes).hexdigest()}  {name}\n')
        (usb_store / 'v1.1.0' / name).write_bytes(self.content)
        (usb_store / 'v1.1.0' / 'PREBUILT-SHA256SUMS').write_text(f'{self.sha256}  {name}\n')

        mounts, unmounts = [], []

        def fake_run(cmd, **kwargs):
            if cmd[0] == 'mount':
                self.assertIn('ro', cmd[2])
                dev, target = cmd[-2], Path(cmd[-1])
                mounts.append(dev)
                for child in usb_store.iterdir():
                    (target / child.name).symlink_to(child)
                return types.SimpleNamespace(returncode=0)
            if cmd[0] == 'umount':
                target = Path(cmd[1])
                unmounts.append(str(target))
                for child in list(target.iterdir()):
                    child.unlink()
                return types.SimpleNamespace(returncode=0)
            raise AssertionError(f'unexpected subprocess {cmd}')

        sums = self.dir / 'prebuilt.sha256'
        sums.write_text(f'{self.sha256}  {name}\n')
        cache = self.dir / 'cache'
        progress = transfer.started(None, [], 'https://github.com/org/repo/releases/download/v1.1.0', [name])
        with mock.patch.dict(os.environ, {'DISK': str(internal_link)}), \
                mock.patch.multiple(transfer, USB_SYSFS=sysfs, USB_DEV=dev_dir), \
                mock.patch.object(transfer.subprocess, 'run', fake_run), \
                mock.patch.object(urllib.request, 'urlopen', side_effect=AssertionError('should not use Wi-Fi when USB matches')):
            transfer.prebuilt('https://github.com/org/repo/releases/download/v1.1.0', sums, cache, [name], progress)

        self.assertEqual(mounts, [str(dev_dir / 'sdg1')])
        self.assertEqual(len(unmounts), 1)
        self.assertFalse(Path(unmounts[0]).exists())
        self.assertEqual((cache / name).read_bytes(), self.content)
        self.assertEqual(progress.done, len(self.content))

        # When USB only holds a file with the wrong SHA-256, it is skipped and download falls back to network cleanly.
        (usb_store / 'v1.1.0' / name).write_bytes(b'corrupted-usb-copy')
        (usb_store / 'v1.1.0' / 'PREBUILT-SHA256SUMS').unlink()
        (cache / name).unlink()
        net_calls = []
        with mock.patch.dict(os.environ, {'DISK': str(internal_link)}), \
                mock.patch.multiple(transfer, USB_SYSFS=sysfs, USB_DEV=dev_dir), \
                mock.patch.object(transfer.subprocess, 'run', fake_run), \
                mock.patch.object(urllib.request, 'urlopen',
                                  lambda req, timeout=120: (net_calls.append(req.full_url), self._reply(self.content))[1]):
            transfer.prebuilt('https://github.com/org/repo/releases/download/v1.1.0', sums, cache, [name],
                              transfer.Progress(None, 'download', len(self.content)))
        self.assertEqual(len(net_calls), 1)
        self.assertEqual((cache / name).read_bytes(), self.content)

    def test_a_large_cached_member_with_its_checksum_file_is_recognised(self):
        """The host's cache has a .sha256 beside each large member; without it read, a full cache still asked for Wi-Fi."""
        member = dict(file='KernelCache.im4p', bytes=len(self.content), sha256=self.sha256)
        (self.dir / 'KernelCache.im4p').write_bytes(self.content)
        sidecar = self.dir / 'KernelCache.im4p.sha256'
        with mock.patch.object(transfer, 'FAST_VERIFY_MAX', 0), \
                mock.patch.object(transfer, '_iter_cache_folders', lambda **kwargs: [self.dir]):
            for text, found in ((json.dumps(dict(sha256=self.sha256, bytes=len(self.content))), True),
                                (json.dumps(dict(sha256='00' * 32)), False), ('not JSON', True)):
                sidecar.write_text(text)
                self.assertIs(transfer.has_cached_apple_member('26C1', member), found, text)

    def test_a_raw_piece_of_the_ipsw_is_an_apple_member_too(self):
        """What install.sh and install.cmd fetch on the computer: the member as it lies in the IPSW (W-476)."""
        folder, out = self.dir / 'cache', self.dir / 'out'
        out.mkdir()
        (folder / 'apple/26C1').mkdir(parents=True)

        def deflate(data, level):
            engine = zlib.compressobj(level, zlib.DEFLATED, -15)
            return engine.compress(data) + engine.flush()

        for name, data, level in (('text', b'apple kernel collection ' * 60000, 9), ('zeros', bytes(5 << 20), 9),
                                  ('noise', os.urandom(700_001), 6), ('stored', os.urandom(300_000), 0), ('small', b'x', 9)):
            member = dict(file=name, bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
            piece, raw = folder / 'apple/26C1' / (name + transfer.RAW), deflate(data, level)
            broken = bytearray(raw)
            broken[len(raw) // 2] ^= 0xff
            bomb = deflate(data + bytes(200 << 20), 9)
            with mock.patch.object(transfer, '_iter_cache_folders', lambda **kwargs: [folder]), \
                    mock.patch.object(transfer, '_fetch_inputs', side_effect=AssertionError('no network')):
                for bad in (bytes(broken), raw[:len(raw) // 2], b'', bomb, b'<html>login</html>'):
                    piece.write_bytes(bad)
                    progress = transfer.Progress(None, 'update', len(data))
                    self.assertFalse(transfer.has_cached_apple_member('26C1', member), name)
                    self.assertIsNone(transfer.cached_apple_member('26C1', member, out / name, progress), name)
                    self.assertEqual((progress.done, list(out.iterdir())), (0, []), name)
                piece.write_bytes(raw)
                self.assertTrue(transfer.has_cached_apple_member('26C1', member), name)
                progress = transfer.Progress(None, 'update', len(data))
                self.assertEqual(transfer.download_member({'build': '26C1'}, member, out, progress).read_bytes(), data, name)
                self.assertEqual(progress.done, len(data), name)
                (out / name).unlink()

    def test_a_damaged_raw_piece_is_downloaded_normally(self):
        folder, out = self.dir / 'cache', self.dir / 'out'
        out.mkdir()
        (folder / 'apple/26C1').mkdir(parents=True)
        member = dict(file='KernelCache.im4p', bytes=len(self.content), sha256=self.sha256)
        (folder / 'apple/26C1' / ('KernelCache.im4p' + transfer.RAW)).write_bytes(b'damaged')
        asked = []

        def obtain(source, wanted, directory, final, jobs, progress, stop, again):
            asked.append(wanted['file'])
            wanted['compressed'] = len(self.content)
            part = directory / (wanted['file'] + '.part')
            part.write_bytes(self.content)
            return part, hashlib.sha256(part.read_bytes()).hexdigest()

        fetch = dict(obtain=obtain)
        with mock.patch.object(transfer, '_iter_cache_folders', lambda **kwargs: [folder]), \
                mock.patch.object(transfer, '_fetch_inputs', lambda: fetch):
            got = transfer.download_member({'build': '26C1'}, member, out, transfer.Progress(None, 'update', len(self.content)))
        self.assertEqual((asked, got.read_bytes()), (['KernelCache.im4p'], self.content))

    def test_host_ram_shared_and_esp_caches_hit_and_fallback_cleanly_on_corruption(self):
        host_cache = self.dir / 'host_cache'
        partlabels = self.dir / 'partlabels'
        proc_mounts = self.dir / 'proc_mounts'
        shared_store = self.dir / 'shared_fs'
        esp_store = self.dir / 'esp_fs'
        partlabels.mkdir()
        (shared_store / 'piano-cache').mkdir(parents=True)
        (esp_store / 'EFI/UniXNU/Cache').mkdir(parents=True)
        (partlabels / 'shared_data').write_bytes(b'')
        (partlabels / 'esp').write_bytes(b'')
        proc_mounts.write_text('')

        self.assertFalse(transfer.host_cache_present(host_cache))
        host_cache.mkdir()
        self.assertFalse(transfer.host_cache_present(host_cache))
        (host_cache / 'CACHE-READY').write_text('ok\n')
        self.assertTrue(transfer.host_cache_present(host_cache))

        # 1) Content-addressed UEFI module in /run/piano/cache/uefi/<sha256> resolves by digest with zero network calls.
        uefi_bytes = b'pinned-uefi-ffs-module-' * 64
        uefi_sha = hashlib.sha256(uefi_bytes).hexdigest()
        (host_cache / 'uefi').mkdir()
        (host_cache / 'uefi' / uefi_sha).write_bytes(uefi_bytes)
        out_uefi = self.dir / 'fetched_uefi.ffs'
        with mock.patch.multiple(transfer, HOST_CACHE_DIR=host_cache, PARTLABEL_DIR=partlabels,
                                 PROC_MOUNTS=proc_mounts, USB_SYSFS=self.dir / 'no_usb'), \
                mock.patch.object(urllib.request, 'urlopen', side_effect=AssertionError('network should not be called')):
            got = transfer.get('https://raw.githubusercontent.com/org/repo/commit/QcomPkg/Drivers/TestDxe.efi',
                               out_uefi, transfer.Progress(None, 'download', len(uefi_bytes)), uefi_sha)
        self.assertEqual(got.read_bytes(), uefi_bytes)

        # 2) Shared piano-cache/ and ESP EFI/UniXNU/Cache/ mount read-only ephemerally, verify SHA-256, and unmount cleanly.
        shared_name = 'piano-prebuilt-kexts.tar.zst'
        esp_name = 'piano-prebuilt-userland.tar.zst'
        esp_bytes = b'verified-esp-userland-' * 512
        esp_sha = hashlib.sha256(esp_bytes).hexdigest()
        (shared_store / 'piano-cache' / shared_name).write_bytes(self.content)
        (esp_store / 'EFI/UniXNU/Cache' / esp_name).write_bytes(esp_bytes)

        mounts, unmounts = [], []

        def fake_internal_mount(cmd, **kwargs):
            if cmd[0] == 'mount':
                self.assertIn('ro', cmd)
                dev, target = cmd[-2], Path(cmd[-1])
                mounts.append(Path(dev).name)
                src = shared_store if Path(dev).name == 'shared_data' else esp_store
                for child in src.iterdir():
                    (target / child.name).symlink_to(child)
                return types.SimpleNamespace(returncode=0)
            if cmd[0] == 'umount':
                target = Path(cmd[1])
                unmounts.append(target.name)
                for child in list(target.iterdir()):
                    child.unlink()
                return types.SimpleNamespace(returncode=0)
            raise AssertionError(f'unexpected subprocess {cmd}')

        sums = self.dir / 'sums_internal'
        sums.write_text(f'{self.sha256}  {shared_name}\n{esp_sha}  {esp_name}\n')
        dest_dir = self.dir / 'dest_internal'
        with mock.patch.multiple(transfer, HOST_CACHE_DIR=self.dir / 'empty_host',
                                 SHARED_MOUNT_DIR=self.dir / 'no_shared_live',
                                 ESP_MOUNT_DIR=self.dir / 'no_esp_live',
                                 PARTLABEL_DIR=partlabels, PROC_MOUNTS=proc_mounts,
                                 USB_SYSFS=self.dir / 'no_usb'), \
                mock.patch.object(transfer.subprocess, 'run', fake_internal_mount), \
                mock.patch.object(urllib.request, 'urlopen', side_effect=AssertionError('network should not be called')):
            transfer.prebuilt('https://github.com/org/repo/releases/download/v1.2.0', sums, dest_dir,
                              [shared_name, esp_name],
                              transfer.Progress(None, 'download', len(self.content) + len(esp_bytes)))
        self.assertEqual((dest_dir / shared_name).read_bytes(), self.content)
        self.assertEqual((dest_dir / esp_name).read_bytes(), esp_bytes)
        self.assertEqual(len(mounts), len(unmounts))

        # 3) Cached Apple IPSW member + cached WKMS FCS key hit offline, and corrupt cached files fall back cleanly to network.
        apple_bytes = b'apple-kernelcache-payload-' * 1024
        apple_member = {
            'component': 'KernelCache',
            'file': 'kernelcache.release.mac17g',
            'path': 'kernelcache.release.mac17g',
            'bytes': len(apple_bytes),
            'compressed': len(apple_bytes),
            'crc32': f'{zlib.crc32(apple_bytes):08x}',
            'sha256': hashlib.sha256(apple_bytes).hexdigest(),
        }
        apple_cache_file = host_cache / 'apple/26C91' / apple_member['file']
        apple_cache_file.parent.mkdir(parents=True)
        apple_cache_file.write_bytes(apple_bytes)
        prog = transfer.Progress(None, 'download', len(apple_bytes))
        apple_out = self.dir / 'apple_out'
        apple_out.mkdir()
        with mock.patch.multiple(transfer, HOST_CACHE_DIR=host_cache, PARTLABEL_DIR=self.dir / 'no_parts',
                                 USB_SYSFS=self.dir / 'no_usb'), \
                mock.patch.object(transfer, '_fetch_inputs', side_effect=AssertionError('should not invoke HTTP fetch-inputs')):
            res = transfer.download_member({'url': 'https://updates.cdn-apple.com/test.ipsw', 'build': '26C91'},
                                           apple_member, apple_out, prog)
        self.assertEqual(res.read_bytes(), apple_bytes)
        self.assertEqual(prog.done, len(apple_bytes))

        # Corrupt 1 byte in cached Apple member -> cached_apple_member rolls back progress and returns None for clean fallback.
        res.unlink()
        apple_cache_file.write_bytes(b'X' + apple_bytes[1:])
        prog_bad = transfer.Progress(None, 'download', len(apple_bytes))
        with mock.patch.multiple(transfer, HOST_CACHE_DIR=host_cache, PARTLABEL_DIR=self.dir / 'no_parts',
                                 USB_SYSFS=self.dir / 'no_usb'):
            miss = transfer.cached_apple_member('26C91', apple_member, apple_out / apple_member['file'], prog_bad)
        self.assertIsNone(miss)
        self.assertEqual(prog_bad.done, 0)
        self.assertFalse((apple_out / (apple_member['file'] + '.cache.part')).exists())

        # Cached WKMS .fcs.pem key hits offline; corrupt .fcs.pem falls back cleanly to network apple_aea.fcs_key_pem.
        aea_member = {'component': 'OS', 'file': '090-12345.dmg.aea', 'source': '26C91'}
        key_file = host_cache / 'apple/26C91/keys/090-12345.dmg.aea.fcs.pem'
        key_file.parent.mkdir(parents=True)
        key_file.write_bytes(b'VALID-PEM')
        with mock.patch.multiple(transfer, HOST_CACHE_DIR=host_cache, PARTLABEL_DIR=self.dir / 'no_parts',
                                 USB_SYSFS=self.dir / 'no_usb'), \
                mock.patch.object(apple_aea, 'archive_key',
                                  side_effect=lambda vals, pem: b'RAW-KEY' if pem == b'VALID-PEM' else (_ for _ in ()).throw(ValueError('bad pem'))):
            self.assertEqual(transfer.cached_fcs_key(aea_member, FCS_METADATA, build='26C91'), b'RAW-KEY')
            key_file.write_bytes(b'CORRUPT-PEM')
            self.assertIsNone(transfer.cached_fcs_key(aea_member, FCS_METADATA, build='26C91'))

    def test_assembly_offline_ready_verifies_modes_and_excludes_formatted_partitions_on_clean_install(self):
        import assembly
        import macos_release
        import subprocess as sp
        import tarfile

        shared_live = self.dir / 'shared_mount'
        shared_cache = shared_live / 'piano-cache'
        host_cache = self.dir / 'ram_cache'
        shared_cache.mkdir(parents=True)
        host_cache.mkdir(parents=True)

        uefi_blob = b'remote-uefi-driver-binary'
        uefi_sha = hashlib.sha256(uefi_blob).hexdigest()
        recipe = {
            'sources': {
                'piano-uefi': 'https://raw.githubusercontent.com/org/piano-uefi/0123456789abcdef',
                'stock': 'tablet://stock',
            },
            'files': [
                {'source': 'piano-uefi', 'path': 'Drivers/Test.ffs', 'sha256': uefi_sha, 'bytes': len(uefi_blob)},
                {'source': 'stock', 'path': 'abl.elf', 'sha256': 'a' * 64, 'bytes': 16},
            ],
        }
        setup_tar = io.BytesIO()
        recipe_bytes = json.dumps(recipe).encode('utf-8')
        with tarfile.open(fileobj=setup_tar, mode='w') as tar:
            ti = tarfile.TarInfo('setup/uefi.recipe.json')
            ti.size = len(recipe_bytes)
            tar.addfile(ti, io.BytesIO(recipe_bytes))
        setup_zst = sp.check_output(['zstd', '-1', '-q', '-c'], input=setup_tar.getvalue())
        kernel_zst = b'kernel-archive-zst'
        kexts_zst = b'kexts-archive-zst'
        userland_zst = b'userland-archive-zst'
        installer_img = b'ANDROID!installer-v2'

        files = {
            'piano-prebuilt-kernel.tar.zst': kernel_zst,
            'piano-prebuilt-kexts.tar.zst': kexts_zst,
            'piano-prebuilt-setup.tar.zst': setup_zst,
            'piano-prebuilt-userland.tar.zst': userland_zst,
            'installer.img': installer_img,
        }
        sums_path = self.dir / 'prebuilt.sha256'
        sums_path.write_text(''.join(f'{hashlib.sha256(v).hexdigest()}  {k}\n' for k, v in files.items()))

        for k, v in files.items():
            if k != 'installer.img':
                (shared_cache / k).write_bytes(v)
        (shared_cache / 'uefi').mkdir()
        (shared_cache / 'uefi' / uefi_sha).write_bytes(uefi_blob)

        build = macos_release.build()
        _, real_members = transfer.apple_members(build)
        fake_members = {}
        for comp, m in real_members.items():
            payload = f'apple-{comp}-payload'.encode('utf-8')
            fake_members[comp] = {**m, 'bytes': len(payload), 'sha256': hashlib.sha256(payload).hexdigest(), '_data': payload}

        (shared_cache / 'apple' / build).mkdir(parents=True)
        (shared_cache / 'apple' / build / fake_members['KernelCache']['file']).write_bytes(fake_members['KernelCache']['_data'])

        with mock.patch.multiple(transfer, HOST_CACHE_DIR=host_cache, SHARED_MOUNT_DIR=shared_live,
                                 ESP_MOUNT_DIR=self.dir / 'no_esp', PARTLABEL_DIR=self.dir / 'no_parts',
                                 USB_SYSFS=self.dir / 'no_usb'), \
                mock.patch.object(transfer, 'apple_members', return_value=({'build': build}, fake_members)), \
                mock.patch.object(apple_aea, 'metadata', return_value=(0, 0, FCS_METADATA)), \
                mock.patch.object(apple_aea, 'archive_key',
                                  side_effect=lambda vals, pem: b'RAW-KEY' if pem == b'PEM' else (_ for _ in ()).throw(ValueError('bad pem'))):
            # 1) Normal update with ESP env already present -> 100% offline ready!
            self.assertTrue(assembly.offline_ready('update', esp_has_env=True, adopted_system=False, change=False, sums=sums_path))
            # 2) If ESP lacks matching installer env and installer.img is not cached yet -> False; once cached -> True.
            self.assertFalse(assembly.offline_ready('update', esp_has_env=False, adopted_system=False, change=False, sums=sums_path))
            (shared_cache / 'installer.img').write_bytes(installer_img)
            self.assertTrue(assembly.offline_ready('update', esp_has_env=False, adopted_system=False, change=False, sums=sums_path))
            # What the Wi-Fi page says: only what is missing; None when a missing file's size is not known.
            size = dict(esp_has_env=True, adopted_system=False, change=False, sums=sums_path)
            self.assertEqual(assembly.missing_bytes('update', **size), 0)
            collection = shared_cache / 'apple' / build / fake_members['KernelCache']['file']
            collection.unlink()
            self.assertEqual(assembly.missing_bytes('update', **size), fake_members['KernelCache']['bytes'])
            (shared_cache / 'piano-prebuilt-kexts.tar.zst').unlink()
            self.assertIsNone(assembly.missing_bytes('update', **size))
            self.assertEqual(assembly.missing_bytes('update', sizes={'piano-prebuilt-kexts.tar.zst': 100}, **size), 100 + fake_members['KernelCache']['bytes'])
            self.assertIsNone(assembly.missing_bytes('update', sums=self.dir / 'none'))
            (shared_cache / 'piano-prebuilt-kexts.tar.zst').write_bytes(kexts_zst)
            collection.write_bytes(fake_members['KernelCache']['_data'])
            # 3) Adopted system requires the 3 TrustCaches too.
            self.assertFalse(assembly.offline_ready('update', esp_has_env=True, adopted_system=True, change=False, sums=sums_path))
            for tc in assembly.TRUST_CACHES:
                (shared_cache / 'apple' / build / fake_members[tc]['file']).write_bytes(fake_members[tc]['_data'])
            self.assertTrue(assembly.offline_ready('update', esp_has_env=True, adopted_system=True, change=False, sums=sums_path))
            # The same with nothing but the raw pieces the computer brings; any one of them damaged asks for the network again.
            raw = {}
            for name in ('KernelCache', *assembly.TRUST_CACHES):
                path = shared_cache / 'apple' / build / fake_members[name]['file']
                engine = zlib.compressobj(9, zlib.DEFLATED, -15)
                raw[name] = path.with_name(path.name + transfer.RAW)
                raw[name].write_bytes(engine.compress(path.read_bytes()) + engine.flush())
                path.unlink()
            for name, path in raw.items():
                self.assertTrue(assembly.offline_ready('update', esp_has_env=True, adopted_system=True, sums=sums_path))
                self.assertEqual(assembly.missing_bytes('update', esp_has_env=True, adopted_system=True, sums=sums_path), 0)
                good = path.read_bytes()
                path.write_bytes(good[:-6])
                self.assertFalse(assembly.offline_ready('update', esp_has_env=True, adopted_system=True, sums=sums_path), name)
                path.write_bytes(good)
            # 4) Corrupting 1 byte in a cached archive causes offline_ready to return False (triggers Wi-Fi fallback).
            (shared_cache / 'piano-prebuilt-kernel.tar.zst').write_bytes(b'corrupted')
            self.assertFalse(assembly.offline_ready('update', esp_has_env=True, adopted_system=False, change=False, sums=sums_path))
            (shared_cache / 'piano-prebuilt-kernel.tar.zst').write_bytes(kernel_zst)

            # 5) Clean install formats ESP and Shared during partition, so Shared cache alone MUST NOT count as offline_ready!
            for comp, m in fake_members.items():
                (shared_cache / 'apple' / build / m['file']).write_bytes(m['_data'])
                if comp == 'OS' or m.get('plain'):
                    kdir = shared_cache / 'apple' / build / 'keys'
                    kdir.mkdir(exist_ok=True)
                    (kdir / (m['file'] + '.fcs.pem')).write_bytes(b'PEM')
            self.assertFalse(assembly.offline_ready('install', esp_has_env=True, sums=sums_path))

            # Once placed in HOST_CACHE_DIR (or external USB), clean install IS offline_ready!
            for k, v in files.items():
                (host_cache / k).write_bytes(v)
            (host_cache / 'uefi').mkdir()
            (host_cache / 'uefi' / uefi_sha).write_bytes(uefi_blob)
            (host_cache / 'apple' / build / 'keys').mkdir(parents=True)
            for comp, m in fake_members.items():
                (host_cache / 'apple' / build / m['file']).write_bytes(m['_data'])
                if comp == 'OS' or m.get('plain'):
                    (host_cache / 'apple' / build / 'keys' / (m['file'] + '.fcs.pem')).write_bytes(b'PEM')
            self.assertTrue(assembly.offline_ready('install', esp_has_env=False, sums=sums_path))
            # Corrupting the WKMS .fcs.pem key causes offline_ready('install') to return False for Wi-Fi fallback.
            (host_cache / 'apple' / build / 'keys' / (fake_members['OS']['file'] + '.fcs.pem')).write_bytes(b'BAD-PEM')
            self.assertFalse(assembly.offline_ready('install', esp_has_env=False, sums=sums_path))

    def test_zero_proxy_mirror_release_discovery_and_fatal_check_stops_mirror_loop(self):
        import network
        sums_body = (
            f"{'a' * 64}  prebuilt-manifest.json\n"
            f"{'b' * 64}  installer.img\n"
        )

        class _FakeResp:
            def __init__(self, payload, headers=None, url=''):
                self._payload = payload.encode('utf-8')
                self.headers = headers or {}
                self._url = url
                self.status = 200

            def read(self, *_):
                return self._payload

            def geturl(self):
                return self._url

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

        called_urls = []

        def fake_open(req, timeout=10):
            url = req.full_url if hasattr(req, 'full_url') else str(req)
            called_urls.append((url, timeout))
            if 'api.github.com' in url or not any(url.startswith(m) for m in transfer.GITHUB_MIRRORS):
                raise urllib.error.URLError('direct GitHub blocked without proxy')
            if url.endswith('/main/VERSION'):
                return _FakeResp('1.2.0\n', url=url)
            if url.endswith('/v1.2.0/PREBUILT-SHA256SUMS'):
                return _FakeResp(sums_body, url=url)
            raise urllib.error.URLError(f'unexpected {url}')

        with mock.patch.dict(os.environ, {k: '' for k in transfer.PROXY_ENVS}, clear=False), \
                mock.patch.object(urllib.request, 'urlopen', side_effect=fake_open):
            rel = network.latest_release()
        self.assertEqual(rel['version'], '1.2.0')
        self.assertIn('/v1.2.0/installer.img', rel['image_url'])
        # Direct api.github.com probe used fast 5s timeout without proxy!
        self.assertEqual(called_urls[0][1], network.DIRECT_API_TIMEOUT)

        # Fatal check error (e.g. SHA-256 matched or self-image environment mismatch) stops immediately after 1 download
        # instead of re-downloading 96 MiB across all 3 mirrors!
        dl_calls = []

        def fake_stream(candidate, destination, part, progress, told, fast_probe, bypass_proxy=False):
            dl_calls.append(candidate)
            part.write_bytes(b'96mib-image')
            return len(b'96mib-image')

        def fatal_check(part):
            err = RuntimeError('downloaded installer.img: initramfs.img differs from the running environment')
            err.fatal_download = True
            raise err
        fatal_check.verified = True

        with mock.patch.object(transfer, '_download_stream', side_effect=fake_stream), \
                mock.patch.object(transfer, 'local_cached_file', return_value=None):
            with self.assertRaisesRegex(RuntimeError, 'differs from the running environment'):
                transfer.download('https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.0.0/installer.img',
                                  self.dir / 'installer.img', transfer.Progress(None, 'download', 11), fatal_check)
        self.assertEqual(len(dl_calls), 1, 'fatal check failure must not re-download across mirrors')


if __name__ == '__main__':
    unittest.main()
