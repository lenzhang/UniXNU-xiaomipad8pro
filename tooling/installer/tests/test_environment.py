#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_network.py
# (SelfImage) and test_tablet.py (SelfUpdate).
# Changed: the program that knows the environment's files and the transfers are the real ones, over a server on this host.
"""The installation environment on the ESP: known by its own digests, fetched and resumed, and replaced in one rename wherever the
power goes."""
import contextlib
import gzip
import hashlib
import http.server
import io
import json
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import tomllib
import types
import unittest
from unittest import mock

INSTALLER = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(INSTALLER))
import assembly  # noqa: E402
import environment  # noqa: E402
from hyperos_builds import newc  # noqa: E402
from layout import Refusal  # noqa: E402
import network  # noqa: E402
import transfer  # noqa: E402

BOOT_BYTES = 96 << 20 >> 6   # a small boot_a
# As tooling/k273/build-k273-esp.py writes it with a maintenance Linux.
MENU = '''version = 1
[boot]
timeout = 0
default = "macos"
[kits]
autoload = false
[[entry]]
id = "macos"
title = "macOS"
type = "xnu"
path = "Payloads/k273/kernel.macho"
initrd = "Payloads/k273/scratch-data.img"
args = "debug=0x44"
'''
MAINT = '''[[entry]]
id = "maint-linux"
title = "Maintenance"
type = "linux"
path = "Payloads/maint-1/Image"
initrd = "Payloads/maint-1/initrd.gz"
args = "rdinit=/init"
'''
# piano-self-image as the tablet runs it, with its two inputs from the tablet's files read from the test's.
SELF_IMAGE = '''
import pathlib, runpy, sys
files = {'/etc/piano-installer.json': sys.argv[1], '/proc/cmdline': sys.argv[2]}
read = pathlib.Path.read_text
pathlib.Path.read_text = lambda self, *a, **k: read(pathlib.Path(files.get(str(self), self)), *a, **k)
sys.argv = sys.argv[3:]
runpy.run_path(sys.argv[0], run_name='__main__')
'''


def sha(data):
    return hashlib.sha256(data).hexdigest()


def boot_image(kernel, ramdisk, dtb, cmdline):
    """An Android v2 boot image: a header page, then the gzipped kernel, the ramdisk and the DTB on pages."""
    kernel = gzip.compress(kernel, mtime=0)
    header = bytearray(4096)
    struct.pack_into('<8s10I', header, 0, b'ANDROID!', len(kernel), 0, len(ramdisk), 0, 0, 0, 0, 4096, 2, 0)
    header[64:64 + len(cmdline)] = cmdline
    struct.pack_into('<IIQ', header, 1644, 1660, len(dtb), 0)
    image = bytes(header) + b''.join(part + bytes(-len(part) % 4096) for part in (kernel, ramdisk, dtb))
    return image + bytes(BOOT_BYTES - len(image))


class Release:
    """An environment of VERSION: its files, and installer.img, sealed to the size of boot_a. RECORD: what its initramfs says of it."""

    def __init__(self, version, build=b'', record=()):
        files = {'Image': b'kernel ' * 9999 + version.encode() + build, 'piano.dtb': b'dtb ' * 99 + version.encode()}
        self.sums = b'%064d  piano-prebuilt-kernel.tar.zst\n' % len(build)
        meta = dict(version=version, kernel_sha256=sha(files['Image']), dtb_sha256=sha(files['piano.dtb'])) | dict(record)
        files['initramfs.img'] = newc({'etc/piano-installer.json': json.dumps(meta).encode(), 'opt/piano/prebuilt.sha256': self.sums}) + \
            os.urandom(BOOT_BYTES // 2) + build
        self.version = version
        self.line = 'rdinit=/init piano.initrd_sha256=' + sha(files['initramfs.img'])
        self.image = boot_image(files['Image'], files['initramfs.img'], files['piano.dtb'], self.line.encode())
        self.files = files | {'cmdline': self.line.encode() + b'\n'}
        self.directory = environment.env_directory(version, self.line)


OLD, NEW = Release('0.2.0-dp2'), Release('0.2.0-dp3')


class Server(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        data = self.server.files.get(self.path)
        if data is None:
            return self.send_error(404)
        first, last = map(int, self.headers['Range'].removeprefix('bytes=').split('-'))
        self.server.asked.append((self.path, first))
        if first >= len(data):
            return self.send_error(416)
        piece = data[first:last + 1]
        self.send_response(206)
        self.send_header('Content-Range', f'bytes {first}-{first + len(piece) - 1}/{len(data)}')
        self.send_header('Content-Length', str(len(piece)))
        self.end_headers()
        self.wfile.write(piece)

    def log_message(self, *args):
        pass


class Stop(Exception):
    """A reset of the tablet."""


class Tablet(environment.Environment):
    """The rest of the installer on the tablet, over a directory that stands for the ESP and one for the environment's root."""

    def __init__(self, folder, work, target=None):
        self.root, self.store, self.work = folder / 'root', folder / 'esp', work
        self.target_release, self.commands, self.shown = target, [], []
        self.channel, self.fb = self, types.SimpleNamespace(variable=lambda name: hex(BOOT_BYTES))
        self.events = types.SimpleNamespace(step=lambda name: None, status=lambda *a: None, transferred=lambda *args: self.shown.append(args))
        work.mkdir(parents=True)

    def path(self, name):
        return self.root / name.lstrip('/')

    @contextlib.contextmanager
    def esp(self, write=False, table=None):
        yield self.store

    def assembly(self):
        return vars(transfer)

    def check_power(self):
        pass

    def put(self, root, rel, source):
        target = root / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        staged = target.with_name(target.name + '.NEW')
        with Path(source).open('rb') as src, staged.open('wb') as dst:
            shutil.copyfileobj(src, dst, 4 << 20)
        staged.replace(target)

    def put_bytes(self, root, rel, data):
        (self.work / 'staged').write_bytes(data)
        self.put(root, rel, self.work / 'staged')

    def run(self, command):
        self.commands.append(command)
        words = shlex.split(command.removeprefix('if ').removesuffix('; then echo present; fi'))
        if words[0] == 'piano-self-image':
            done = subprocess.run([sys.executable, '-c', SELF_IMAGE, self.path('/etc/piano-installer.json'), self.path('/proc/cmdline'),
                                   INSTALLER / 'piano-self-image', *words[1:]], capture_output=True, text=True)
            if command.startswith('if '):
                return '' if done.returncode else 'present'
            if done.returncode:
                raise RuntimeError(done.stderr.strip())
        elif command not in ('sync', 'installer-device set-next-boot maintenance'):
            raise AssertionError('Unexpected command: ' + command)
        return ''


class OnTheEsp(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir, self.runs = Path(folder.name), 0
        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Server)
        self.server.asked = []
        self.base = f'http://127.0.0.1:{self.server.server_port}'
        self.server.files = {'/new/installer.img': NEW.image, '/old/installer.img': OLD.image,
                             '/new/sums': f'{"0" * 64}  other\n{sha(NEW.image)}  installer.img\n'.encode()}
        threading.Thread(target=self.server.serve_forever, kwargs=dict(poll_interval=0.01), daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        output = contextlib.redirect_stdout(io.StringIO())
        output.__enter__()
        self.addCleanup(output.__exit__, None, None, None)

    def tablet(self, directory=OLD.directory):
        """A tablet whose menu starts OLD, which is running, in DIRECTORY; None: a fresh ESP."""
        self.runs += 1
        folder = self.dir / f'tablet-{self.runs}'
        for rel, data in {'root/etc/piano-installer.json': json.dumps(dict(
                version=OLD.version, url=self.base + '/old/installer.img', kernel_sha256=sha(OLD.files['Image']),
                dtb_sha256=sha(OLD.files['piano.dtb']))).encode(), 'root/proc/cmdline': b'androidboot.mode=normal ' + OLD.files['cmdline'],
                f'esp/{environment.DIR}/backup/boot_a.img': b'stock boot', f'esp/{environment.DIR}/install.log': b'log'}.items():
            (folder / rel).parent.mkdir(parents=True, exist_ok=True)
            (folder / rel).write_bytes(data)
        if directory:
            for name, data in OLD.files.items():
                (folder / 'esp' / directory).mkdir(exist_ok=True)
                (folder / 'esp' / directory / name).write_bytes(data)
            (folder / 'esp' / environment.MENU).parent.mkdir(parents=True, exist_ok=True)
            (folder / 'esp' / environment.MENU).write_text(environment.set_installer(MENU, directory, OLD.line))
        return folder

    def open(self, folder, target=None):
        self.runs += 1
        return Tablet(folder, self.dir / f'work-{self.runs}', target)

    def update(self, folder, sums='/new/sums', image='/new/installer.img'):
        tablet = self.open(folder, dict(version=NEW.version, sums_url=self.base + sums, image_url=self.base + image))
        tablet.update_installer()
        return tablet

    def held(self, folder):
        return {p.relative_to(folder / 'esp').as_posix(): p.read_bytes() for p in (folder / 'esp').rglob('*') if p.is_file()}

    def started(self, folder):
        """The environment the boot menu starts: its directory, and whose files are there."""
        files = self.held(folder)
        entry = next(e for e in tomllib.loads(files[environment.MENU].decode())['entry'] if e['id'] == 'maint-linux')
        directory = 'EFI/UniXNU/' + str(Path(entry['path']).parent)
        found = {name: files.get(f'{directory}/{name}') for name in environment.ENV}
        self.assertEqual([entry[key] for key in environment.ENTRY], [f'{directory}/{name}'.removeprefix('EFI/UniXNU/') for name in environment.ENTRY.values()])
        self.assertEqual(entry['args'].encode() + b'\n', found['cmdline'])
        return directory, next((r.version for r in (OLD, NEW) if r.files == found), None)

    def test_this_releases_environment_is_fetched_once_and_started(self):
        folder = self.tablet(directory=None)
        tablet = self.open(folder)
        tablet.fetch_env(None)
        self.assertEqual(tablet.environment, (OLD.directory, OLD.line))   # write_menu() makes the menu of a fresh ESP
        self.assertEqual({n: d for n, d in self.held(folder).items() if n.startswith(OLD.directory)},
                         {f'{OLD.directory}/{name}': data for name, data in OLD.files.items()})
        self.assertEqual(tablet.shown[-1][:2], ('download', BOOT_BYTES))
        self.assertEqual(tablet.env_bytes, BOOT_BYTES)
        tablet.transferred('download', 5, 100)
        self.assertEqual(tablet.shown[-1], ('download', 5 + BOOT_BYTES, 100 + BOOT_BYTES))
        self.server.asked.clear()
        again = self.open(folder)
        again.fetch_env(None)
        self.assertEqual((again.environment, self.server.asked), (tablet.environment, []))

    def test_what_an_attempt_left_of_the_image_is_not_fetched_again(self):
        folder = self.tablet()
        (folder / 'esp' / environment.DIR / 'installer.img.part').write_bytes(NEW.image[:5000])
        self.update(folder)
        self.assertEqual(self.server.asked, [('/new/sums', 0), ('/new/installer.img', 5000)])
        self.assertEqual(self.started(folder), (NEW.directory, NEW.version))

    def test_an_image_that_is_not_the_released_one_changes_nothing(self):
        folder = self.tablet()
        before = self.held(folder)
        for image, message in (('/old/installer.img', 'SHA-256 .*, expected'), ('/none', 'Not Found')):
            with self.subTest(image=image), self.assertRaisesRegex((ValueError, OSError), message):
                self.update(folder, image=image)
            self.assertEqual({name: data for name, data in self.held(folder).items() if not name.endswith('.part')}, before)
        damaged = bytearray(OLD.image)
        damaged[damaged.index(b'dtb dtb')] ^= 1
        self.server.files['/old/installer.img'] = bytes(damaged)
        fresh = self.tablet(directory=None)
        with self.assertRaisesRegex(ValueError, r'damaged or not the released one \(piano.dtb\)'):
            self.open(fresh).fetch_env(None)
        self.assertNotIn(OLD.directory + '/Image', self.held(fresh))

    def test_another_build_of_this_version_is_put_on_the_esp(self):
        """Feedback f1a92d08: the running installer 1.3.0 was not the build of 1.3.0 its release had, and every attempt stopped there."""
        published = Release(OLD.version, b'published')
        self.server.files['/old/installer.img'] = published.image
        folder = self.tablet(directory=None)
        tablet = self.open(folder)
        tablet.fetch_env(None)
        self.assertEqual(tablet.environment, (published.directory, published.line))
        self.assertEqual(tablet.release_sums.read_bytes(), published.sums)
        self.assertNotEqual(published.directory, OLD.directory)
        held = self.held(folder)
        self.assertEqual({n: d for n, d in held.items() if n.startswith(published.directory)},
                         {f'{published.directory}/{name}': data for name, data in published.files.items()})
        # The next attempt looks at the first page of the release's image and downloads nothing.
        self.server.asked.clear()
        again = self.open(folder)
        again.fetch_env(None)
        self.assertEqual((again.environment, again.release_sums.read_bytes(), again.env_bytes, self.held(folder)),
                         (tablet.environment, published.sums, 0, held))
        self.assertEqual(self.server.asked, [('/old/installer.img', 0)])
        # The running build itself has its own list.
        self.server.files['/old/installer.img'] = OLD.image
        same = self.open(self.tablet(directory=None))
        same.fetch_env(None)
        self.assertEqual((same.environment, same.release_sums), ((OLD.directory, OLD.line), None))

    def test_a_cache_with_the_running_build_installs_whatever_the_release_has(self):
        """The computer or a USB disk brought the running build whole; the release page has another build of the version now. Nothing of the
        page is needed, or asked for."""
        self.server.files['/old/installer.img'] = Release(OLD.version, b'published').image
        cache, names = self.dir / 'cache', ['piano-prebuilt-kernel.tar.zst', 'piano-prebuilt-kexts.tar.zst', 'piano-prebuilt-setup.tar.zst']
        cache.mkdir()
        (cache / 'installer.img').write_bytes(OLD.image)
        for name in names:
            (cache / name).write_bytes(b'running ' + name.encode())
            self.server.files['/old/' + name] = b'published ' + name.encode()
        own = self.dir / 'prebuilt.sha256'
        own.write_text(''.join(f'{sha((cache / name).read_bytes())}  {name}\n' for name in names))
        published = {name: sha(self.server.files['/old/' + name]) for name in ('installer.img', *names)}
        release = types.SimpleNamespace(source=self.base + '/old', sums=own, names=names, out=self.dir / 'out')
        for place in ('HOST_CACHE_DIR', 'usb'):
            folders = {'include_internal': True, 'include_usb': True}
            with self.subTest(place), mock.patch.object(network, 'release_sums', lambda url: published), \
                    mock.patch.object(network, 'github_sums', lambda url: published), \
                    mock.patch.object(network, 'released_initramfs', lambda url: 'f' * 64), \
                    mock.patch.object(transfer, 'HOST_CACHE_DIR', cache) if place == 'HOST_CACHE_DIR' else \
                    mock.patch.object(transfer, '_iter_cache_folders', lambda **where: iter([cache] if where == folders else [])):
                self.server.asked.clear()
                folder = self.tablet(directory=None)
                tablet = self.open(folder)
                tablet.fetch_env(None)
                self.assertEqual((tablet.environment, tablet.release_sums), ((OLD.directory, OLD.line), None))
                taken = assembly.archives(release, self.dir / f'taken-{place}', transfer.Progress(None, 'download', 0))
                self.assertEqual([(taken / name).read_bytes() for name in names], [b'running ' + name.encode() for name in names])
                self.assertEqual((release.sums, self.server.asked), (own, []))

    def test_another_build_that_is_not_what_it_says_is_not_taken(self):
        for record, what in ((dict(version='0.2.0-dp9'), 'version'), (dict(kernel_sha256='0' * 64), 'Image'), (dict(dtb_sha256='0' * 64), 'piano.dtb')):
            with self.subTest(what=what):
                self.server.files['/old/installer.img'] = Release(OLD.version, b'published', record).image
                folder = self.tablet(directory=None)
                with self.assertRaisesRegex(Refusal, 'damaged or not the released one') as stopped:
                    self.open(folder).fetch_env(None)
                self.assertEqual((stopped.exception.check, stopped.exception.seen), ('environment-damaged', dict(part=what)))
                self.assertFalse([name for name in self.held(folder) if name.endswith('/Image')])

    def test_a_mirrors_image_is_checked_against_githubs_hash(self):
        """A mirror could hand over any installer that is whole by its own record."""
        published = Release(OLD.version, b'published')
        self.server.files['/old/installer.img'] = published.image
        for listed, taken in (({'installer.img': sha(published.image)}, True), ({'installer.img': sha(OLD.image)}, False), ({}, True)):
            with self.subTest(listed=listed), mock.patch.object(network, 'github_sums', lambda url: listed):
                folder = self.tablet(directory=None)
                tablet = self.open(folder)
                if taken:
                    tablet.fetch_env(None)
                    self.assertEqual(tablet.environment, (published.directory, published.line))
                else:
                    with self.assertRaisesRegex(Refusal, r'not the released one \(SHA-256\)'):
                        tablet.fetch_env(None)
                    self.assertFalse([name for name in self.held(folder) if name.endswith('/Image')])

    def test_the_hashes_of_a_release_come_from_github_before_any_mirror(self):
        base = 'https://github.com/owner/repo/releases/download/v1/'
        listing, api = base + 'PREBUILT-SHA256SUMS', 'https://api.github.com/repos/owner/repo/releases/tags/v1'
        mirror = transfer.GITHUB_MIRRORS[0] + '/' + listing
        of = lambda digit: (digit * 64 + '  installer.img\n').encode()   # noqa: E731
        digests = json.dumps(dict(assets=[dict(name='installer.img', digest='sha256:' + '2' * 64), dict(name='old', digest=None)])).encode()
        for answers, github, any_ in (({listing: of('1'), api: digests, mirror: of('3')}, '1', '1'), ({api: digests, mirror: of('3')}, '2', '2'),
                                      ({api: b'{"message": "rate limit"}', mirror: of('3')}, None, '3'), ({}, None, None)):
            def opened(url, idx, timeout, headers=None, follow_redirects=True):
                if url not in answers:
                    raise OSError('unreachable')
                return io.BytesIO(answers[url])
            with self.subTest(answers=sorted(answers)), mock.patch.object(network, '_open_candidate', opened), \
                    mock.patch.dict(transfer._STICKY_MIRRORS, {('https://github.com/', transfer._proxy_signature()): transfer.GITHUB_MIRRORS[0]}):
                want = lambda digit: {'installer.img': digit * 64} if digit else {}   # noqa: E731
                self.assertEqual((network.github_sums(base + 'installer.img'), network.release_sums(base)), (want(github), want(any_)))

    def test_the_published_build_is_known_from_its_first_page(self):
        self.assertEqual(network.released_initramfs(self.base + '/old/installer.img'), sha(OLD.files['initramfs.img']))
        self.server.files['/page/installer.img'] = b'<html>piano.initrd_sha256=' + b'a' * 64
        for url in (self.base + '/page/installer.img', self.base + '/none/installer.img', '/a/file', ''):
            self.assertIsNone(network.released_initramfs(url))

    def test_an_image_taken_up_from_another_ones_part_is_fetched_whole(self):
        folder = self.tablet(directory=None)
        (folder / 'esp' / environment.DIR / 'installer.img.part').write_bytes(NEW.image[:BOOT_BYTES - 5000])
        tablet = self.open(folder)
        tablet.fetch_env(None)
        self.assertEqual(tablet.environment, (OLD.directory, OLD.line))
        self.assertEqual([first for name, first in self.server.asked if name == '/old/installer.img'][:2], [BOOT_BYTES - 5000, 0])

    def test_without_room_the_one_there_stays(self):
        for enough in (0, 1):   # for nothing, and for the download but not for what is in it
            folder = self.tablet()
            before = self.held(folder)
            free = iter([1 << 20] * enough + [1])
            with self.subTest(enough=enough), self.assertRaisesRegex(ValueError, 'which has 0 MiB free; the one there stays'), \
                    mock.patch.object(environment.os, 'statvfs', lambda path: types.SimpleNamespace(f_frsize=4096, f_bavail=next(free))):
                self.update(folder)
            self.assertEqual(self.held(folder), before)

    def test_the_updaters_maintenance_system_keeps_its_files(self):
        folder = self.tablet(directory=None)
        files = {environment.MENU: (MENU + MAINT).encode(), 'EFI/UniXNU/Payloads/maint-1/Image': b'kernel',
                 'EFI/UniXNU/Payloads/maint-1/initrd.gz': b'initrd'}
        for name, data in files.items():
            (folder / 'esp' / name).parent.mkdir(parents=True, exist_ok=True)
            (folder / 'esp' / name).write_bytes(data)
        self.update(folder)
        self.assertEqual(self.started(folder), (NEW.directory, NEW.version))
        held = self.held(folder)
        self.assertEqual({name: held.get(name) for name in files if name != environment.MENU},
                         {name: data for name, data in files.items() if name != environment.MENU})

    def test_another_build_of_the_same_version_has_a_directory_of_its_own(self):
        self.assertNotEqual(*(Release('0.2.0', build).directory for build in (b'1', b'2')))

    def test_the_environment_is_on_the_disk_before_the_menu_names_it_and_the_old_one_goes_after(self):
        folder, order = self.tablet(), []
        run, rename, remove = Tablet.run, Path.replace, shutil.rmtree

        def replaced(path, target):
            order.append(Path(target).name)
            return rename(path, target)
        with mock.patch.object(Tablet, 'run', lambda t, command: (order.append(command.split()[0]), run(t, command))[1]), \
                mock.patch.object(Path, 'replace', replaced), \
                mock.patch.object(shutil, 'rmtree', lambda path, **options: (order.append('remove'), remove(path, **options))):
            self.update(folder)
        self.assertEqual(order, ['piano-self-image', *environment.ENV, 'sync', Path(environment.MENU).name, 'sync', 'remove',
                                 'installer-device'])

    @contextlib.contextmanager
    def power_cut(self, at):
        """The power goes at the AT-th thing done to the ESP: a file half written, or a rename, a removal or a sync not done."""
        left = [at]

        def cutting(real, half=None):
            def call(*args, **kwargs):
                left[0] -= 1
                if left[0] <= 0:
                    if half and not left[0]:
                        half(*args)
                    raise Stop
                return real(*args, **kwargs)
            return call

        def half(src, dst, length=0):
            data = src.read()
            dst.write(data[:len(data) // 2])
        run = Tablet.run
        with mock.patch.object(shutil, 'copyfileobj', cutting(shutil.copyfileobj, half)), \
                mock.patch.object(shutil, 'rmtree', cutting(shutil.rmtree)), \
                mock.patch.object(Path, 'replace', cutting(Path.replace)), mock.patch.object(Path, 'unlink', cutting(Path.unlink)), \
                mock.patch.object(Tablet, 'run', lambda t, command: (cutting(run) if command == 'sync' else run)(t, command)):
            yield left

    def test_the_menu_starts_a_whole_environment_wherever_the_power_goes(self):
        before = after = 0
        kept = {f'{environment.DIR}/{name}' for name in ('backup/boot_a.img', 'install.log')}
        for at in range(1, 100):
            folder = self.tablet()
            with self.subTest(at=at), self.power_cut(at) as left:
                try:
                    self.update(folder)
                except Stop:
                    pass
            found = self.started(folder)
            self.assertIn(found, [(OLD.directory, OLD.version), (NEW.directory, NEW.version)])
            before, after = before + (found[1] == OLD.version), after + (found[1] == NEW.version)
            if left[0] > 0:
                break
            self.update(folder)
            self.assertEqual(self.started(folder), (NEW.directory, NEW.version))
            self.assertEqual({name for name in self.held(folder) if name != environment.MENU},
                             kept | {f'{NEW.directory}/{name}' for name in environment.ENV})
        self.assertTrue(before > 8 and after > 2, (before, after))


class Menu(unittest.TestCase):
    def test_only_the_entry_the_picker_starts_changes(self):
        tail = '[[entry]]\nid = "ubuntu"\ntitle = "Ubuntu"\ntype = "action"\naction = "ubuntu"\n'
        for before, where in ((MENU, None), (MENU + tail, None), (MENU + MAINT + tail, 'EFI/UniXNU/Payloads/maint-1')):
            with self.subTest(before=before):
                self.assertEqual(environment.installer_directory(before), where)
                after = before
                for args in ('console=tty0 quoted="x"', r'a=\1'):
                    after = environment.set_installer(after, environment.DIR + '/b', args)
                    entry = tomllib.loads(after)['entry']
                    self.assertEqual(environment.installer_directory(after), environment.DIR + '/b')
                    self.assertEqual([e for e in entry if e['id'] == 'maint-linux'], [dict(
                        id='maint-linux', title='Install and update', type='linux', path='Installer/b/Image',
                        initrd='Installer/b/initramfs.img', dtb='Installer/b/piano.dtb', args=args)])
                self.assertTrue(after.startswith(MENU) and (tail in before) == (tail in after))

    def test_what_the_user_wrote_in_the_entry_stays(self):
        note = '# mine: do not touch\n'
        after = environment.set_installer(MENU + MAINT + note + '[extra]\nkey = 1  # kept\n', environment.DIR + '/b', 'c')
        self.assertTrue(after.endswith(note + '[extra]\nkey = 1  # kept\n'))


if __name__ == '__main__':
    unittest.main()
