#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027, Leo Zhang. All rights reserved.
"""Host test of build-release: which version a commit may get, the initramfs writer, and what may not be in a public set.

The parts themselves are checked by the build: the release gate and the rehearsal run in it."""
import contextlib
import getpass
import gzip
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import lzma
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
LOADER = importlib.machinery.SourceFileLoader('build_release', str(HERE / 'build-release'))
build = importlib.util.module_from_spec(importlib.util.spec_from_loader('build_release', LOADER))
LOADER.exec_module(build)

HOME = '/Users/' + 'somebody'
KEY = bytes(range(128, 256)) * 2
NAMES = [HOME, '/Volumes/disk', 'Somebodys-Mac']


def tar_of(files):
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode='w') as tar:
        for name, data in files.items():
            row = tarfile.TarInfo(name)
            row.size = len(data)
            tar.addfile(row, io.BytesIO(data))
    return out.getvalue()


def boot_image(ramdisk):
    """An Android v2 boot image with RAMDISK as far as split_boot() reads it."""
    head = bytearray(4096)
    head[:8] = b'ANDROID!'
    for at, value in ((8, 3), (16, len(ramdisk)), (36, 4096), (40, 2), (1648, 3)):
        struct.pack_into('<I', head, at, value)
    return b''.join(part + bytes(-len(part) % 4096) for part in (bytes(head), b'krn', ramdisk, b'dtb'))


class Versions(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.repo = self.tmp / 'repo'
        self.repo.mkdir()
        self.git('init', '-q')
        self.first = self.commit('1.3.9')
        self.base = self.tmp / 'base'
        self.base.mkdir()
        (self.base / 'prebuilt-manifest.json').write_text(json.dumps(dict(version='1.3.9', commit=self.first)))
        (self.base / 'installer.img').touch()
        rows = [f'{name} = "{self.base}"' for name in build.SETTINGS if name != 'work'] + [f'work = "{self.tmp / "work"}"']
        self.site = self.tmp / 'site.toml'
        self.site.write_text('\n'.join([f'repo = "{self.repo}"', f'work = "{self.tmp / "pipeline"}"', '[release]', *rows]) + '\n')

    def git(self, *command):
        return subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@t.invalid', *command], cwd=self.repo, check=True,
                              env=GIT_ENV, capture_output=True, text=True).stdout.strip()

    def commit(self, version):
        (self.repo / 'VERSION').write_text(version + '\n')
        self.git('add', 'VERSION')
        self.git('commit', '-q', '--allow-empty', '-m', version)
        return self.git('rev-parse', 'HEAD')

    def made(self, rev, version=None, out='out', environment=None):
        from argparse import Namespace
        return build.Release(Namespace(site=self.site, rev=rev, version=version, out=self.tmp / out, environment=environment))

    def release(self, *args, **options):
        return self.made(*args, **options).version

    def test_a_published_version_stays_with_its_commit(self):
        self.assertEqual(self.release(self.first), '1.3.9')
        later = self.commit('1.3.9')
        with self.assertRaisesRegex(build.Red, 'is published'):
            self.release(later)
        self.assertEqual(self.release(later, '1.3.10-rc1'), '1.3.10-rc1')

    def test_a_release_has_its_own_version_only(self):
        new = self.commit('1.3.10')
        self.assertEqual(self.release(new), '1.3.10')
        with self.assertRaisesRegex(build.Red, 'a test build is'):
            self.release(new, '1.3.11')
        self.git('tag', 'v1.3.10')
        for version in (None, '1.3.10'):
            with self.assertRaisesRegex(build.Red, 'published already'):
                self.release(new, version)
        self.git('tag', 'v1.3.11-rc1')
        with self.assertRaisesRegex(build.Red, 'published already'):
            self.release(new, '1.3.11-rc1')

    def test_a_test_version_may_be_in_the_tree(self):
        self.assertEqual(self.release(self.commit('1.3.10-rc2')), '1.3.10-rc2')

    def test_the_folder_has_to_be_new(self):
        (self.tmp / 'full').mkdir()
        (self.tmp / 'full/installer.img').touch()
        with self.assertRaisesRegex(build.Red, 'not empty'):
            self.release(self.first, out='full')

    def test_a_missing_setting_is_named(self):
        self.site.write_text(self.site.read_text().replace('uefi = ', 'other = '))
        with self.assertRaisesRegex(build.Red, r'\[release\] has no uefi'):
            self.release(self.first)

    def test_another_environment_passes_the_same_test(self):
        name = 'tooling/installer/build-environment'
        (self.repo / name).parent.mkdir(parents=True)
        (self.repo / name).write_text('new')
        self.git('add', name)
        new = self.commit('1.3.10')

        def image(path, text, program):
            files = {build.SOURCE + name: (0o100644, text), 'bin': (0o40755, b''), 'bin/touch': (0o100755, program)}
            path.write_bytes(boot_image(lzma.compress(build.write_newc(files), check=lzma.CHECK_CRC32)))
            return path
        image(self.base / 'installer.img', b'old', b'1')
        stale, right = image(self.tmp / 'stale.img', b'older', b'2'), image(self.tmp / 'right.img', b'new', b'2')
        for environment in (None, stale):   # the base's, or one that is not of this commit either
            made = self.made(new, environment=environment)
            made.src = self.repo
            with self.assertRaisesRegex(build.Red, f'not the installer\'s environment of this commit: {name}'):
                made.installer()
        made = self.made(new, environment=right)
        made.src = self.repo
        said = io.StringIO()
        with contextlib.redirect_stdout(said), self.assertRaises(Exception) as stopped:
            made.installer()   # past the test; this repository has no more to pack
        self.assertNotIsInstance(stopped.exception, build.Red)
        self.assertRegex(said.getvalue(), r'not as in v1\.3\.9: bin/touch \(changed\)\n')
        with self.assertRaisesRegex(build.Red, 'the environment: no '):
            self.made(new, environment=self.tmp / 'none.img')


class Initramfs(unittest.TestCase):
    TREE = {'bin': (0o40755, b''), 'bin/a': (0o100755, b'program'), 'bin/b': (0o120777, b'a'), 'bin-x': (0o100644, b''), 'init': (0o100755, b'#!')}

    def test_it_comes_back_the_same(self):
        raw = build.write_newc(self.TREE)
        self.assertEqual(build.read_newc(raw), self.TREE)
        self.assertEqual(build.write_newc(build.read_newc(raw)), raw)
        self.assertEqual(list(build.read_newc(raw)), ['bin', 'bin/a', 'bin/b', 'bin-x', 'init'])   # a folder before what is in it
        with self.assertRaises((build.Red, ValueError)):
            build.read_newc(raw[:-200])

    def test_new_files_bring_their_folders(self):
        made = build.with_files(self.TREE, {'opt/piano/x': (0o100644, b'x')})
        self.assertEqual((made['opt'], made['opt/piano']), ((0o40755, b''), (0o40755, b'')))
        self.assertEqual(made['bin'], self.TREE['bin'])

    def test_a_changed_environment_is_seen(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            names = ('tooling/installer/build-environment', 'tooling/installer/patches/one.patch')
            for name in names:
                (repo / name).parent.mkdir(parents=True, exist_ok=True)
                (repo / name).write_text(name)
            (repo / (names[1] + '.license')).write_text('no image of build-environment has this')
            subprocess.run(['git', 'init', '-q'], cwd=repo, env=GIT_ENV, check=True)
            subprocess.run(['git', 'add', '.'], cwd=repo, env=GIT_ENV, check=True)
            image = {build.SOURCE + name: (0o100644, name.encode()) for name in names} | {build.SOURCE + 'README.md': (0o100644, b'old')}
            self.assertEqual(build.changed_environment(image, repo), [])
            (repo / names[1]).write_text('other')
            self.assertEqual(build.changed_environment(image, repo), [names[1]])
            del image[build.SOURCE + names[0]]
            self.assertEqual(build.changed_environment(image, repo), list(names))


@unittest.skipUnless(shutil.which('zstd', path=build.PATH), 'no zstd')
class Public(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.dist, self.secret = self.tmp / 'dist', self.tmp / 'private'
        self.dist.mkdir()
        (self.secret / 'power').mkdir(parents=True)
        self.key = self.secret / 'power/mipps-keys.bin'
        self.key.write_bytes(KEY)

    def found(self, known=(), tracked=()):
        return build.leaks(self.dist, self.secret, [self.key], set(known), set(tracked), NAMES)

    def put(self, data):
        """DATA in each place a set has for a file: an archive, an archive in it, the initramfs, the pack, and alone."""
        for path in self.dist.iterdir():
            path.unlink()
        inner = tar_of({'userland/files/x': data})
        packed = subprocess.run(['zstd', '-qc'], input=tar_of({'setup/x': data, 'setup/userland-update.tar': inner}), capture_output=True,
                                check=True, env={'PATH': build.PATH}).stdout
        (self.dist / 'piano-prebuilt-setup.tar.zst').write_bytes(packed)
        (self.dist / 'installer.img').write_bytes(boot_image(lzma.compress(build.write_newc({'etc/x': (0o100644, data)}), check=lzma.CHECK_CRC32)))
        (self.dist / 'directmetal-1-arm64e.tar.gz').write_bytes(gzip.compress(tar_of({'B.bundle/x': data})))
        (self.dist / 'install.sh').write_bytes(data)
        return {'piano-prebuilt-setup.tar.zst:setup/x', 'piano-prebuilt-setup.tar.zst:setup/userland-update.tar:userland/files/x',
                'installer.img:etc/x', 'directmetal-1-arm64e.tar.gz:B.bundle/x', 'install.sh'}

    def test_a_clean_set(self):
        self.put(b'built in /build/piano, by Somebody Else, for /Users/Shared and ' + KEY[:10] + bytes(64))
        self.assertEqual(self.found(), [])

    def test_only_this_macs_folders_become_build(self):
        system = b'\0/System/Volumes/Preboot\0/System/Volumes/disk/x\0/Users/Shared\0/Volumes/disk2/x\0/Volumes/Other\0'
        own = HOME.encode() + b'/xnu/a.c\0/Volumes/disk/kb/b.c\0"/Volumes/disk"'
        data = build.neutral(system + own, NAMES)
        self.assertEqual(data[:len(system)], system)
        self.assertEqual(data[len(system):].replace(b'//', b'/').count(b'/build'), 3)
        self.assertEqual(len(data), len(system + own))
        self.assertFalse([name for name in NAMES if name.encode() in data[len(system):]])

    def test_names_are_found_everywhere(self):
        for name in (HOME.encode() + b'/x.c', b'Somebodys-Mac.local', b'/Volumes/disk/x'):
            data = b'\0' + name + b'\0'
            places = self.put(data)
            # Published before or not: that is no reason for a name or a key.
            found = self.found(known=[hashlib.sha256(data).hexdigest()])
            self.assertEqual({row[0] for row in found}, places)
            self.assertEqual({row[1:] for row in found}, {(hashlib.sha256(data).hexdigest(), 'names this Mac, its user or its volume')})

    def test_a_part_of_a_key_is_found_everywhere(self):
        sha = hashlib.sha256(KEY)
        for part in (KEY[16:48], sha.digest(), sha.hexdigest().encode()):
            places = self.put(b'\xcf\xfa\xed\xfe' + bytes(33) + part + bytes(9))
            found = self.found()
            self.assertEqual({row[0] for row in found}, places)
            self.assertEqual({row[2] for row in found}, {'holds a charger key or the digest of the key file'})

    def test_a_private_file_is_found_everywhere(self):
        data = b'the calibration of one tablet, which is long enough'
        (self.secret / 'calibration').write_bytes(data)
        places = self.put(data)
        self.assertEqual({row[0] for row in self.found()}, places)
        self.assertEqual({row[2] for row in self.found()}, {'is a file of private/'})
        self.assertEqual(self.found(known=[hashlib.sha256(data).hexdigest()]), [])
        blob = hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()
        self.assertEqual(self.found(tracked=[blob]), [])   # a copy of a public file of the repository

    @unittest.skipUnless(sys.platform == 'darwin', 'the command runs on a Mac')
    def test_this_mac_has_names(self):
        names, user = build.own_names(), getpass.getuser()
        self.assertIn('/Users/' + user, names)
        self.assertTrue(any(name in f'Darwin Kernel Version 27.0.0: Sat Jan  2 2027; {user}:obj/X' for name in names))


if __name__ == '__main__':
    unittest.main()
