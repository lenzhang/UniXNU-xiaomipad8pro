#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise a tiny synthetic SDK, including a real C and C++ compile."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parents[1]
CONFIG = 'DEVELOPMENT_ARM64_BCM2837'
NAME = 'k27-kext-sdk'


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


class KextSDK(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='kext sdk ')
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.repo = self.root / 'repo'
        self.tools = self.repo / 'tooling/k27'
        self.tools.mkdir(parents=True)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(('K27_', 'PIANO_', 'GIT_'))}
        self.env.update(PIANO_K27_TREE='/nonexistent', PIANO_TEST_NO_DISASSEMBLY='1')
        self.git('init', '-q')
        write(self.repo / '.gitignore', '/out/\n')
        for name in ('k27_tree.py', 'k27-tree.sh', 'k27-sdk-env.sh', 'build-native-kext.py', 'prepare-kext-sdk.py'):
            shutil.copyfile(HERE / name, self.tools / name)
        (self.tools.parent / 'pipeline').mkdir()
        shutil.copyfile(HERE.parent / 'pipeline/ccache.py', self.tools.parent / 'pipeline/ccache.py')
        write(self.tools.parent / 'kernel/xnu.json', '{"tag":"synthetic"}')
        self.tree = self.root / 'configured tree'
        self.sdk = self.repo / 'out' / NAME
        self.prepare = [sys.executable, self.tools / 'prepare-kext-sdk.py']
        self.build = [sys.executable, self.tools / 'build-native-kext.py', 'Fixture']
        self.shell = ['bash', '-euc', 'D=$PWD; . "$D/tooling/k27/k27-sdk-env.sh" headers; echo "$K27_HEADER_ROOT"']
        self.obj = self.tree / 'out/x12377/build/xnu/k27-native-obj'
        include = self.tree / 'out/k27/xnu/bsd'
        write(self.root / 'real.h', '#define VALUE 42\n')
        include.mkdir(parents=True)
        (include / 'fixture.h').symlink_to(self.root / 'real.h')
        write(include / 'unused.h', 'excluded')
        ignorelist = self.obj / 'san/kasan-denylist-arm64'
        write(ignorelist, f'src:{self.tree}/out/k27/xnu/bsd/example.c\n')
        inventory = ['xnu/bsd/fixture.h', 'obj/san/kasan-denylist-arm64']
        for recipe, source, n in [('bsd/DEVELOPMENT/bsd_init.o.json', 'one.c', 1),
                                  ('iokit/DEVELOPMENT/IOPlatformExpert.cpo.json', 'two.cpp', 2)]:
            path = self.obj / CONFIG / recipe
            write(path.parent / 'meta_features.h', f'#define LANGUAGE {n}\n')
            inventory.append('obj/' + str((path.parent / 'meta_features.h').relative_to(self.obj)))
            original = str(self.tree / source)
            record = {'file': original, 'directory': str(path.parent),
                      'arguments': ['clang', '-c', original, '-o', 'example.o', '-I', '.', '-I', str(include),
                                    '-include', 'meta_features.h', '-fsanitize=signed-integer-overflow',
                                    '-fsanitize-ignorelist=' + str(ignorelist)]}
            write(path, json.dumps(record) + ',\n')
            write(self.root / source, '#include <fixture.h>\n' + f'#if LANGUAGE != {n} || VALUE != 42\n#error inputs\n#endif\n'
                  + f'int fixture{n}(void) {{ return VALUE; }}\n')
            self.build.append(self.root / source)
        self.inventory = self.tools / 'k27-kext-inputs.txt'
        write(self.inventory, '\n'.join(sorted(inventory)) + '\n')

    def git(self, *args):
        subprocess.run(['git', *args], cwd=self.repo, env=self.env, check=True, capture_output=True)

    def command(self, cmd, *, fail=False, **env):
        result = subprocess.run(cmd, env={**self.env, **env}, cwd=self.repo, text=True, capture_output=True)
        self.assertEqual(bool(result.returncode), fail, result.stdout + result.stderr)
        return result.stderr if fail else result.stdout

    def create(self):
        self.command(self.prepare, PIANO_K27_TREE=self.tree)

    def test_reproducible_minimal_bundle(self):
        self.create()
        another = self.root / 'another'
        self.command([*self.prepare, '--tree', self.tree, '--out', another])
        self.assertEqual((another / 'SHA256SUMS').read_bytes(), (self.sdk / 'SHA256SUMS').read_bytes())
        self.assertFalse((self.sdk / 'xnu/bsd/fixture.h').is_symlink())
        self.assertFalse((self.sdk / 'xnu/bsd/unused.h').exists())
        self.assertEqual((self.sdk / 'obj/san/kasan-denylist-arm64').read_text(), 'src:*/xnu/bsd/example.c\n')
        for row in (self.sdk / 'SHA256SUMS').read_text().splitlines():
            sha, name = row.split('  ', 1)
            data = (self.sdk / name).read_bytes()
            self.assertEqual(hashlib.sha256(data).hexdigest(), sha)
            self.assertNotIn(bytes(self.tree), data)
        self.command([*self.prepare, '--verify'])

    def test_corruption_and_missing_files(self):
        self.create()
        for name in ('xnu/bsd/fixture.h', NAME + '.json', 'SHA256SUMS'):
            path = self.sdk / name
            data = path.read_bytes()
            with self.subTest(name=name):
                path.write_bytes(data + b' ')
                self.command([*self.prepare, '--verify'], fail=True)
                self.command(self.build, fail=True)
                path.unlink()
                self.command([*self.prepare, '--verify'], fail=True)
                path.write_bytes(data)
        write(self.sdk / 'xnu/bsd/unlisted.h', 'extra')
        self.assertIn('unlisted', self.command([*self.prepare, '--verify'], fail=True))

    def test_missing_tree(self):
        for cmd in (self.prepare, self.build, self.shell):
            error = self.command(cmd, fail=True)
            self.assertEqual(len(error.splitlines()), 1)
            self.assertIn('python3 tooling/k27/prepare-kext-sdk.py', error)

    def test_no_partial_bundle_or_unignored_checkout(self):
        self.command([*self.prepare, '--tree', self.tree, '--out', self.repo / 'tracked'], fail=True)
        self.assertFalse((self.repo / 'tracked').exists())
        (self.root / 'real.h').unlink()
        self.command(self.prepare, PIANO_K27_TREE=self.tree, fail=True)
        self.assertFalse(self.sdk.exists())

    def test_shell_precedence_and_common_dir(self):
        self.assertEqual(self.command(self.shell, PIANO_K27_TREE=self.tree).strip(), str(self.tree / 'out/x12377'))
        self.create()
        self.git('add', '.gitignore', 'tooling')
        self.git('-c', 'user.name=Test', '-c', 'user.email=test@example.org', 'commit', '-qm', 'fixture')
        linked = self.root / 'linked'
        self.git('worktree', 'add', '-q', '--detach', linked)
        self.repo = linked
        self.assertEqual(self.command(self.shell, PIANO_K27_TREE=self.tree).strip(), str(self.sdk / 'headers'))
        local = linked / 'out' / NAME
        shutil.copytree(self.sdk, local)
        self.assertEqual(self.command(self.shell).strip(), str(local / 'headers'))
        self.assertEqual(self.command(self.shell, PIANO_K27_SDK=self.sdk).strip(), str(self.sdk / 'headers'))
        self.command(self.shell, fail=True, PIANO_K27_SDK=self.root / 'missing', PIANO_K27_TREE=self.tree)

    @unittest.skipUnless(shutil.which('clang'), 'needs clang')
    def test_compile_with_tree_removed(self):
        deps = self.root / 'deps'
        self.command(self.build, PIANO_K27_TREE=self.tree, K27_KEXT_DEPS=deps)
        listing = self.command([*self.prepare, '--tree', self.tree, '--list-deps', deps])
        self.assertEqual(listing, self.inventory.read_text())
        self.create()
        shutil.rmtree(self.tree)
        (self.root / 'real.h').unlink()
        self.command(self.build)
        relocated = self.root / 'relocated sdk'
        self.sdk.rename(relocated)
        self.command(self.build, PIANO_K27_SDK=relocated, PIANO_K27_TREE='/nonexistent')
        objects = json.loads((self.repo / 'out/native-kexts/Fixture/objects.json').read_text())
        self.assertEqual(len(objects), 2)
        self.assertTrue(all(Path(o).stat().st_size for o in objects))

    def test_prelinked_ci_with_local_sdk(self):
        self.create()
        ci = self.tools.parent / 'ci/build-kexts.sh'
        ci.parent.mkdir()
        shutil.copyfile(HERE.parent / 'ci' / ci.name, ci)
        # Neither kernel builder exists in this fixture. Exercise the real
        # shell helper in both CI passes, including a stale legacy override.
        write(self.tools / 'build-native-image.sh', """#!/bin/bash
set -eu
D=$PWD
. "$D/tooling/k27/k27-sdk-env.sh" headers
[ "$K27_RECIPE_DIR" = "$D/out/k27-kext-sdk/recipes" ]
[ "$KERNEL" = "$D/$KC_LINE.macho" ]
[ -z "${PIANO_K27_TREE:-}" ]
echo "$KC_LINE" >> invocations
mkdir -p out/native-kexts/Fixture
echo "$KC_LINE" > out/native-kexts/Fixture/Fixture.o
""")
        write(self.tools / 'kext/Fixture.json', '{}')
        write(self.repo / 'k27.macho', 'reference')
        write(self.repo / 'k273.macho', 'relinked')
        self.command(['bash', ci], K27_DIR=self.tree, K27_KC='vma2', K273_KC='mac17j',
                     K27_REFERENCE_KERNEL=self.repo / 'k27.macho', K273_KERNEL=self.repo / 'k273.macho',
                     K27_REFERENCE_KERNEL_SHA256=hashlib.sha256(b'reference').hexdigest())
        self.assertEqual((self.repo / 'invocations').read_text().splitlines(), ['k27', 'k273'])
        self.assertTrue((self.repo / 'out/ci/out/piano-kexts.tar.gz').is_file())

    @unittest.skipUnless(shutil.which('zstd'), 'needs zstd')
    def test_archive_reproducible(self):
        self.create()
        a, b = self.root / 'a.tar.zst', self.root / 'b.tar.zst'
        for path in (a, b):
            self.command([*self.prepare, '--verify', '--archive', path])
        self.assertEqual(a.read_bytes(), b.read_bytes())
        self.command([*self.prepare, '--verify', '--archive', self.sdk / 'nested.tar.zst'], fail=True)
        self.command([*self.prepare, '--verify'])


if __name__ == '__main__':
    unittest.main()
