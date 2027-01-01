#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/image/test_tablet_assembly.py.
# Changed: this repository's module; the last class.
"""The place of the downloads on the macOS partition, and what a failed attempt leaves there for the next."""
import contextlib
import errno
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[4]))
from tooling.persist.volumes import apfs_vm, build_volumes, direct  # noqa: E402
import memory_check  # noqa: E402


class ScratchReuse(unittest.TestCase):
    KEY = {'offset': 1 << 30, 'bytes': 30 << 30, 'macos': '26C62'}

    def mount(self, fsck, key):
        """mount_scratch over a directory standing for the filesystem, its marker from KEY; e2fsck exits FSCK."""
        with tempfile.TemporaryDirectory() as folder:
            directory = Path(folder)
            (directory / direct.MARKER).write_text(json.dumps(key))
            (directory / 'apple').mkdir()
            calls = []

            def run(command, **options):
                calls.append(command[0])
                if command[0] == 'mkfs.ext4':
                    for path in directory.iterdir():
                        (path.rmdir if path.is_dir() else path.unlink)()
                return mock.Mock(returncode=fsck if command[0] == 'e2fsck' else 0)
            with mock.patch.object(direct.subprocess, 'run', run):
                result = direct.mount_scratch('/dev/loop9', directory, self.KEY)
            return result, calls, json.loads((directory / direct.MARKER).read_text()), (directory / 'apple').is_dir()

    def test_same_geometry_and_build_is_mounted_again(self):
        for fsck in (0, 1):
            self.assertEqual(self.mount(fsck, self.KEY), ('reused', ['e2fsck', 'mount'], self.KEY, True))

    def test_other_build_or_geometry_or_damage_is_made_anew(self):
        for fsck, key in [(0, dict(self.KEY, macos='26D50')), (0, dict(self.KEY, bytes=31 << 30)),
                          (0, dict(self.KEY, offset=2 << 30)), (4, self.KEY), (8, self.KEY)]:
            with self.subTest(fsck=fsck, key=key):
                result, calls, marker, kept = self.mount(fsck, key)
                self.assertEqual((result, calls[-2:], marker, kept), ('new', ['mkfs.ext4', 'mount'], self.KEY, False))


class Place(unittest.TestCase):
    def test_a_small_partition_leaves_the_downloads_their_room_and_a_large_one_the_whole_workspace(self):
        for gib in (64, 65, 100, 400):
            first, pages = direct.workspace_of(gib << 30, direct.system_disk.store_pages(gib << 30))
            self.assertGreaterEqual((gib << 30) - (first + pages) * direct.PAGE, direct.SCRATCH)
            self.assertGreater(pages * direct.PAGE, 32 << 30)   # macOS with the default account ends at 22.2 GiB
        self.assertEqual(pages * direct.PAGE, direct.WORKSPACE)

    def test_a_failure_leaves_the_marker_and_an_installation_that_ends_takes_it_away(self):
        with tempfile.TemporaryDirectory() as folder:
            directory, calls = Path(folder), []

            def run(command, **options):
                calls.append(command)
                return mock.Mock(returncode=8 if command[0] == 'e2fsck' and len(calls) == 1 else 0)
            with mock.patch.object(direct.subprocess, 'run', run), \
                    mock.patch.object(direct.subprocess, 'check_output', return_value='/dev/loop3\n'):
                states = []
                for failure in (OSError('the network went away'), None):
                    try:
                        with direct.scratch_filesystem('/dev/x', 4096, 8192, directory, dict(macos='26C60')) as state:
                            states.append(state)
                            if failure:
                                raise failure
                    except OSError:
                        self.assertEqual(json.loads((directory / direct.MARKER).read_text()),
                                         dict(macos='26C60', offset=4096, bytes=8192))
            self.assertEqual(states, ['new', 'reused'])
            self.assertFalse((directory / direct.MARKER).exists())
            self.assertEqual([c for c in calls if c[0] == 'losetup'], [['losetup', '--detach', '/dev/loop3']] * 2)


class Zeros(unittest.TestCase):
    """direct.zero() on a file standing for the partition: what the ioctls do to it is the device's kind."""
    PIECE, START, LENGTH = 4 * direct.PAGE, 2 * direct.PAGE, 10 * direct.PAGE   # two pieces and a half

    def zero(self, discard, held=range(14), fault=None):
        """(what zero() returned or raised, the pages that are not zero after it, the ranges it wrote, the progress), and the ranges it
        discarded in self.discards. DISCARD: 'zeros'
        (provisioning type 3), 'keeps' (type 2) or an errno; HELD: the pages of 14 that hold data; FAULT: the byte a write fails at."""
        writes, progress, self.discards = [], [], []

        def ioctl(fd, request, argument):
            at, size = struct.unpack('<QQ', argument)
            if request == direct.BLKDISCARD:
                self.discards.append((at, size, len(progress)))
                if isinstance(discard, int):
                    raise OSError(discard, os.strerror(discard))
                if discard == 'keeps':
                    return
            else:
                self.assertEqual(request, direct.BLKZEROOUT)
                if at == fault:
                    raise OSError(errno.EIO, os.strerror(errno.EIO))
                writes.append((at, size))
            os.pwrite(fd, bytes(size), at)
        with tempfile.NamedTemporaryFile() as disk:
            disk.write(b''.join((b'x' if page in held else b'\0') * direct.PAGE for page in range(14)))
            disk.flush()
            with mock.patch.object(direct.fcntl, 'ioctl', ioctl), mock.patch.object(direct, 'PIECE', self.PIECE), \
                    mock.patch.object(direct, 'DISCARD', 2 * self.PIECE, create=True), \
                    mock.patch.object(direct.os, 'O_DIRECT', 0, create=True), contextlib.redirect_stdout(io.StringIO()):
                try:
                    result = direct.zero(disk.name, self.START, self.LENGTH, lambda *seen: progress.append(seen))
                except OSError as error:
                    result = error
            data = Path(disk.name).read_bytes()
        left = [page for page in range(14) if any(data[page * direct.PAGE:(page + 1) * direct.PAGE])]
        return result, left, writes, progress

    def test_a_device_that_reads_zeros_after_a_discard_is_not_written(self):
        result, left, writes, progress = self.zero('zeros')
        self.assertEqual((result, left, writes), (0, [0, 1, 12, 13], []))   # what lies around the range stays
        self.assertEqual(progress, [(n * direct.PAGE, self.LENGTH) for n in (0, 4, 8, 10)])

    def test_one_that_keeps_its_data_or_takes_no_discard_is_written_where_it_holds_some(self):
        for discard in ('keeps', errno.EOPNOTSUPP):
            self.assertEqual(self.zero(discard)[:3], (self.LENGTH, [0, 1, 12, 13], [
                (2 * direct.PAGE, self.PIECE), (6 * direct.PAGE, self.PIECE), (10 * direct.PAGE, 2 * direct.PAGE)]))
            self.assertEqual(self.zero(discard, held=(1, 7))[:3], (self.PIECE, [1], [(6 * direct.PAGE, self.PIECE)]))

    def test_the_range_is_discarded_in_pieces_with_progress_before_and_between(self):
        """One ioctl over 40 GiB shows nothing until the device has answered for all of it, and a tablet that dies in it leaves no place."""
        self.zero('zeros')
        # (first byte, bytes, how many times progress had been told by then)
        self.assertEqual(self.discards, [(self.START, 2 * self.PIECE, 1), (self.START + 2 * self.PIECE, 2 * direct.PAGE, 3)])
        self.zero(errno.EOPNOTSUPP)
        self.assertEqual(len(self.discards), 1)   # asked once

    def test_a_fault_names_its_place(self):
        fault = 6 * direct.PAGE
        error = self.zero('keeps', fault=fault)[0]
        self.assertEqual((error.errno, f'{self.PIECE} bytes at {fault}' in str(error)), (errno.EIO, True))
        error = self.zero(errno.EIO)[0]
        self.assertEqual((error.errno, 'discard' in str(error)), (errno.EIO, True))


class Cryptexes(unittest.TestCase):
    """build_volumes.cryptexes() over directories standing for the volumes; its scripts run with this computer's tools."""
    FILES = {'OS/System/Library/dyld/dyld_shared_cache_arm64e': b'arm' * 5000, 'OS/usr/lib/a b.dylib': b'lib' * 3000, 'App/Applications/x': b'app',
             'OS/System/Library/dyld/dyld_shared_cache_x86_64': b'not copied'}

    def copy(self, storage):
        """STORAGE(the volume): what the storage makes of the copy, seen once memory is dropped. self.printed: what was printed; self.jobs."""
        self.jobs = []
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name, data in self.FILES.items():
                (root / 'in' / name).parent.mkdir(parents=True, exist_ok=True)
                (root / 'in' / name).write_bytes(data)
                os.utime(root / 'in' / name, (1798829099, 1798829099))   # whole seconds: the tar of an older macOS keeps no more
            (root / 'm').mkdir()
            (root / 'disk').touch()

            def job(tools, name, container, volume, script, log, inputs, writable=True):
                self.assertEqual(({key: kind for key, (_, kind) in inputs.items()}, volume), ({'App': 'apfs', 'OS': 'apfs'}, 2))
                script = script.replace('/in/', f'{root}/in/').replace('/bin/busybox ', '').replace('/usr/bin/tar', 'tar')
                run = subprocess.run(['bash', '-euo', 'pipefail', '-c', script], cwd=root / 'm', stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                log.write_text(run.stdout.replace(f'{root}/in/', '/in/'))
                if run.returncode:
                    raise apfs_vm.Failed(name)
            self.printed = io.StringIO()
            with mock.patch.object(build_volumes, 'volume_job', lambda *args, **options: self.jobs.append(args[1]) or job(*args, **options)), \
                    mock.patch.object(memory_check, 'forget_pages', lambda fd: storage(root / 'm')), contextlib.redirect_stdout(self.printed):
                build_volumes.cryptexes(mock.Mock(work=root / 'tools'), (root / 'disk', 0, 1), root / 'os.dmg', root / 'app.dmg')
            for name, data in self.FILES.items():
                if 'x86_64' not in name:
                    self.assertEqual((root / 'm/Cryptexes' / name).read_bytes(), data)
                    self.assertEqual((root / 'm/Cryptexes' / name).stat().st_mtime, (root / 'in' / name).stat().st_mtime)
            self.assertEqual({str(p.relative_to(root / 'm/Cryptexes')) for p in (root / 'm').rglob('*') if p.is_file()},
                             {name for name in self.FILES if 'x86_64' not in name})

    def test_a_right_copy_passes_without_the_files_left_out(self):
        self.copy(lambda volume: None)
        self.assertEqual((self.jobs, self.printed.getvalue()), (['cryptex', 'cryptex-verify'], ''))

    def test_the_files_the_storage_gives_back_wrong_are_written_again_alone(self):
        faults = iter([('OS/usr/lib/a b.dylib', 'App/Applications/x'), ('OS/usr/lib/a b.dylib',)])

        def change(volume):
            for name in next(faults, ()):
                path = volume / 'Cryptexes' / name
                path.write_bytes(path.read_bytes()[:-1] + b'?')
        self.copy(change)
        self.assertEqual(self.jobs, ['cryptex', 'cryptex-verify'] + ['cryptex-again', 'cryptex-verify'] * 2)
        self.assertRegex(self.printed.getvalue(), r'CRYPTEX \./OS/usr/lib/a b\.dylib .*differ')
        self.assertIn('AGAIN Cryptexes: 1 pieces read back wrong', self.printed.getvalue())

    def test_a_file_that_stays_wrong_ends_it(self):
        def change(volume):
            path = volume / 'Cryptexes/App/Applications/x'
            path.write_bytes(b'bad')
        with self.assertRaisesRegex(ValueError, r'内存或存储.*（Cryptexes）.*重试.* / .*memory or storage.*\(Cryptexes\)') as caught:
            self.copy(change)
        self.assertLess(len(str(caught.exception)), 420)   # setup_server.MAX_ERROR_DETAIL
        self.assertEqual(self.jobs.count('cryptex-again'), memory_check.ROUNDS - 1)


if __name__ == '__main__':
    unittest.main()
