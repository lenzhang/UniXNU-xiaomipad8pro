#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host fixtures for the standalone kernel recipe and patch transaction."""

import hashlib
import importlib
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest import mock

driver = importlib.import_module('build-kernel')
source = driver.source
REPO = source.REPO


def entry(path, content):
    return {'path': path, 'sha256': hashlib.sha256(content).hexdigest()}


class KernelTests(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory(prefix='piano-kernel-test-')
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

    def test_dry_run_selects_the_lines_and_variants_without_creating_a_tree(self):
        root = self.root / 'unused'
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(('PIANO_', 'K27_', 'K273_'))}
        env.update(K27_BUILD_ROOT=str(root), PIANO_K27_TREE=str(root / 'missing'), HOME=str(self.root))
        for line in ('k27', 'k273'):
            wrapper = REPO / ('tooling/ci/k27-kernel.sh' if line == 'k27' else 'tooling/k273/prepare-k27-tree.sh')
            for wc in (False, True):
                for options in (False, True):
                    with self.subTest(line=line, wc=wc, options=options):
                        result = subprocess.check_output(['bash', wrapper, '--dry-run'], env=dict(
                            env, PIANO_K27_GPU_TIER_WC=str(int(wc)), PIANO_K27_ARMDT_OPTIONS=str(int(options))), text=True)
                        plan = json.loads(result)
                        self.assertEqual(plan['line'], line)
                        paths = [patch['path'] for patch in plan['patches']]
                        self.assertEqual([int(Path(path).name[:4]) for path in paths[:54]], list(range(1, 55)))
                        self.assertTrue(all(path.startswith('k27-baseline/') for path in paths[49:52]))
                        self.assertTrue(all(path.startswith('k27/') for path in paths[52:54]))
                        self.assertEqual(any(path.startswith('k27/0077-') for path in paths), wc)
                        self.assertEqual(any(path.startswith('k27/0078-') for path in paths), line == 'k273')
                        self.assertEqual(paths[-1].startswith('armdtplatform/'), options)
                        self.assertIn('armcpu/0001-piano-runtime-spi-affinity.patch', paths)
                        if line == 'k273':
                            topology = paths.index('k27/0100-k27-piano-oryon-topology.patch')
                            idle = paths.index('k27/0101-k27-edge-prime-cpu.patch')
                            prime = paths.index('k27/0147-k27-piano-oryon-prime-first.patch')
                            self.assertLess(topology, idle)
                            self.assertLess(idle, prime)
                            desktop = paths.index('k27/0156-k27-shared-auth-and-desktop.patch')
                            census = 'k27/0157-k27-piano-vmfault-census.patch'
                            self.assertEqual(paths[desktop + 1], census)
                            self.assertNotIn(census, plan['held'])
                            batch = 'k27/0158-k27-piano-mthp64k-zerofill-hint.patch'
                            self.assertEqual(paths[desktop + 2], batch)
                            self.assertNotIn(batch, plan['held'])
                            recycle = 'k27/0159-k27-piano-mthp64k-recycle-preflight.patch'
                            occupancy = 'k27/0160-k27-piano-mthp64k-occupancy-rangetlbi-timebase.patch'
                            hotpath = 'k27/0161-k27-piano-hotpath-strip.patch'
                            self.assertEqual(paths[desktop + 3:desktop + 6], [recycle, occupancy, hotpath])
                            self.assertNotIn(recycle, plan['held'])
                            self.assertNotIn(occupancy, plan['held'])
                            self.assertNotIn(hotpath, plan['held'])
                            relink = paths.index('k273/0001-darwin26-syscalls.patch')
                            self.assertTrue(paths[relink - 1].startswith('k27/0066-'))
                            self.assertEqual(paths[relink + 1], 'k273/0002-k273-pipe2-retval-abi.patch')
                            self.assertEqual(paths[relink + 2], 'k273/0003-k273-pipe2-clofork.patch')
                            self.assertEqual(paths[relink + 3], 'k273/0004-amfi-launch-constraint-data.patch')
                            self.assertEqual(paths[relink + 4],
                                             'k273/0005-bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch')
                            self.assertEqual(paths[relink + 5],
                                             'k273/0006-vm-copyout-shared-region-bounds-on-check-np-enomem.patch')
                            self.assertTrue(paths[relink + 6].startswith('k27/0067-'))
                        self.assertFalse(root.exists())

    def test_the_held_patches_are_part_of_both_plans_and_come_out_unless_opted_in(self):
        root = self.root / 'unused'
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(('PIANO_', 'K27_', 'K273_'))}
        env.update(K27_BUILD_ROOT=str(root), PIANO_K27_TREE=str(root / 'missing'), HOME=str(self.root),
                   PIANO_K27_GPU_TIER_WC='1')
        held = source.inputs.held_patches()
        self.assertEqual([name[:4] for name in held], ['0073'])  # 0071 left HELD 2026-12-10 (next daily)
        self.assertTrue(all((REPO / 'patches/k27' / name).is_file() for name in held))
        plans = {opt_in: json.loads(subprocess.check_output(
            ['bash', REPO / 'tooling/ci/k27-kernel.sh', '--dry-run'], text=True,
            env=dict(env, PIANO_K27_HELD_PATCHES=opt_in))) for opt_in in ('0', '1')}
        self.assertEqual(plans['0']['held'], [f'k27/{name}' for name in held])
        self.assertEqual(plans['1']['held'], [])
        names = [[Path(patch['path']).name for patch in plan['patches']] for plan in plans.values()]
        self.assertEqual(names[0], names[1])  # the later hunks' context needs the held patches in place
        self.assertTrue(set(held) <= set(names[0]))
        original, source.inputs.held_patches = source.inputs.held_patches, lambda: ['0999-missing.patch']
        try:
            with self.assertRaisesRegex(ValueError, 'not tracked'):
                source.held_patches()
        finally:
            source.inputs.held_patches = original
        self.assertFalse(root.exists())

    def test_staging_takes_a_held_patch_out_from_under_the_later_patches(self):
        upstream = self.root / 'upstream'
        upstream.mkdir()
        source.git(upstream, 'init', '-q')
        (upstream / 'code.c').write_text('int top(void) {\n\treturn 1;\n}\n')
        source.git(upstream, 'add', '-A')
        source.git(upstream, 'commit', '-qm', 'original')
        commit = source.revision(upstream, 'HEAD')
        baseline = self.root / 'baseline'
        baseline.mkdir()
        held = (b'--- a/code.c\n+++ b/code.c\n@@ -1,3 +1,6 @@\n int top(void) {\n'
                b'+\tint held = 2;\n+\theld += 3;\n \treturn 1;\n+\treturn held;\n }\n')
        later = (b'--- a/code.c\n+++ b/code.c\n@@ -1,6 +1,8 @@\n int top(void) {\n+\tint later = 0;\n'
                 b' \tint held = 2;\n+\tlater++;\n \theld += 3;\n \treturn 1;\n \treturn held;\n }\n')
        edits = (b'--- a/code.c\n+++ b/code.c\n@@ -1,6 +1,6 @@\n int top(void) {\n \tint held = 2;\n'
                 b'-\theld += 3;\n+\theld += 4;\n \treturn 1;\n \treturn held;\n }\n')
        for name, data in (('held.patch', held), ('later.patch', later), ('edit.patch', edits)):
            (baseline / name).write_bytes(data)
        pin = {'commit': commit, 'sha256': source.tree_sha256(upstream, commit)}
        plan = {'xnu': pin, 'baseline_commit': commit,
                'patches': [entry('baseline/held.patch', held), entry('baseline/later.patch', later)],
                'held': ['baseline/held.patch']}
        first, second, third = (self.root / name for name in ('first', 'second', 'third'))
        state = source.stage(first, plan, str(upstream), baseline)
        self.assertEqual((first / 'code.c').read_text(), 'int top(void) {\n\tint later = 0;\n\tlater++;\n\treturn 1;\n}\n')
        self.assertEqual(state['head'], source.revision(first, 'HEAD'))
        self.assertEqual(state, source.stage(second, plan, str(upstream), baseline))  # a retry sees the finished source
        source.stage(third, dict(plan, held=[]), str(upstream), baseline)
        self.assertEqual((third / 'code.c').read_text(),
                         'int top(void) {\n\tint later = 0;\n\tint held = 2;\n\tlater++;\n\theld += 3;\n'
                         '\treturn 1;\n\treturn held;\n}\n')
        # A later patch that changes a line of the held patch leaves a source that cannot be built.
        with self.assertRaisesRegex(ValueError, 'cannot be withheld'):
            source.stage(self.root / 'fourth', dict(plan, patches=[plan['patches'][0], entry('baseline/edit.patch', edits)]),
                         str(upstream), baseline)
        self.assertFalse((self.root / 'fourth').exists())
        with self.assertRaisesRegex(ValueError, 'removes a line'):
            source.added_lines(b'diff --git a/code.c b/code.c\n--- a/code.c\n+++ b/code.c\n@@ -1,3 +1,3 @@\n'
                               b' int top(void) {\n-\treturn 1;\n+\treturn 2;\n }\n')

    def test_kernel_wrapper_limits_legacy_writes_to_an_explicit_k27_dir(self):
        wrapper = REPO / 'tooling/ci/k27-kernel.sh'
        env = {key: value for key, value in os.environ.items() if not key.startswith(('PIANO_', 'K27_'))}
        env.update(PIANO_K27_TREE=str(self.root / 'existing-legacy-recipes'), HOME=str(self.root))
        result = subprocess.check_output(['bash', wrapper, '--dry-run'], env=env, text=True)
        self.assertEqual(json.loads(result)['line'], 'k27')
        self.assertFalse((self.root / 'existing-legacy-recipes').exists())

    def test_verified_checkout_is_reproducible_and_read_only_on_retry(self):
        upstream = self.root / 'upstream'
        upstream.mkdir()
        source.git(upstream, 'init', '-q')
        tracked = upstream / 'text'
        tracked.write_text('before\n')
        source.git(upstream, 'add', 'text')
        source.git(upstream, 'commit', '-qm', 'original')
        commit = source.revision(upstream, 'HEAD')
        digest = source.tree_sha256(upstream, commit)
        tracked.write_text('after\n')
        change = source.git(upstream, 'diff', '--', 'text', capture=True)
        baseline = self.root / 'baseline'
        baseline.mkdir()
        patch = baseline / '01.patch'
        patch.write_bytes(change)
        # A dirty source mirror should still yield the pinned Git commit.
        tracked.write_text('external edit\n')
        plan = {'xnu': {'commit': commit, 'sha256': digest}, 'baseline_commit': commit,
                'patches': [entry('baseline/01.patch', change)]}
        first, second = self.root / 'first', self.root / 'second'
        with self.assertRaisesRegex(ValueError, 'outside the input directories'):
            source.stage(upstream / 'nested', plan, str(upstream), baseline)
        with self.assertRaisesRegex(ValueError, 'XNU source commit or tree SHA-256'):
            source.stage(first, dict(plan, xnu=dict(plan['xnu'], sha256='0' * 64)), str(upstream), baseline)
        self.assertFalse(first.exists())
        patch.write_bytes(change + b'\n')
        with self.assertRaisesRegex(ValueError, 'patch SHA-256'):
            source.stage(first, plan, str(upstream), baseline)
        self.assertFalse(first.exists())

        bad = change.replace(b'-before', b'-missing')
        patch.write_bytes(bad)
        with self.assertRaisesRegex(ValueError, 'patch does not apply'):
            source.stage(first, dict(plan, patches=[entry('baseline/01.patch', bad)]), str(upstream), baseline)
        self.assertFalse(first.exists())
        patch.write_bytes(change)
        initial = source.stage(first, plan, str(upstream), baseline)
        self.assertEqual(initial, source.stage(second, plan, str(upstream), baseline))
        self.assertEqual(initial, source.stage(first, plan, str(upstream), baseline))
        self.assertEqual((first / 'text').read_text(), 'after\n')
        self.assertEqual(tracked.read_text(), 'external edit\n')
        (first / 'text').write_text('unexpected edit\n')
        with self.assertRaisesRegex(ValueError, 'checkout is dirty'):
            source.stage(first, plan, str(upstream), baseline)

    def test_changed_plan_restages_in_place_and_keeps_unchanged_file_mtimes(self):
        upstream = self.root / 'upstream'
        upstream.mkdir()
        source.git(upstream, 'init', '-q')
        (upstream / 'code.c').write_text('int code = 1;\n')
        (upstream / 'other.c').write_text('int other;\n')
        source.git(upstream, 'add', '-A')
        source.git(upstream, 'commit', '-qm', 'original')
        commit = source.revision(upstream, 'HEAD')
        pin = {'commit': commit, 'sha256': source.tree_sha256(upstream, commit)}
        baseline = self.root / 'baseline'
        baseline.mkdir()
        patches = []
        for number, value in enumerate(('2', '3'), 1):
            data = (b'--- a/code.c\n+++ b/code.c\n@@ -1 +1 @@\n'
                    b'-int code = 1;\n+int code = ' + value.encode() + b';\n')
            (baseline / f'p{number}.patch').write_bytes(data)
            patches.append(entry(f'baseline/p{number}.patch', data))
        first, second = (dict(xnu=pin, baseline_commit=commit, patches=[patch]) for patch in patches)
        checkout = self.root / 'checkout'
        source.stage(checkout, first, str(upstream), baseline)
        self.assertEqual((checkout / 'code.c').read_text(), 'int code = 2;\n')
        os.utime(checkout / 'other.c', ns=(1_000_000_000, 1_000_000_000))
        unchanged = (checkout / 'other.c').stat().st_mtime_ns
        state = source.stage(checkout, second, str(upstream), baseline)
        self.assertEqual((checkout / 'code.c').read_text(), 'int code = 3;\n')
        self.assertEqual((checkout / 'other.c').read_text(), 'int other;\n')
        self.assertEqual((checkout / 'other.c').stat().st_mtime_ns, unchanged, 'git rewrites only the patched source')
        self.assertEqual(state['plan'], second)
        self.assertEqual(source.stage(checkout, second, str(upstream), baseline), state)

    def test_prepare_root_keeps_objects_on_a_source_change_and_cleans_on_a_flags_change(self):
        root = self.root / 'build'
        (root / 'obj').mkdir(parents=True)
        (root / 'obj/a.o').write_text('x')
        (root / 'platform').mkdir()
        (root / 'fakeroot-build').mkdir()
        driver.prepare_root(root, {'source': {'a': 1}, 'toolchain': 't1'})
        self.assertTrue((root / 'obj/a.o').is_file())
        driver.prepare_root(root, {'source': {'a': 2}, 'toolchain': 't1'})
        self.assertTrue((root / 'obj/a.o').is_file(), 'a changed patch plan keeps the compiled objects')
        self.assertTrue((root / 'platform').is_dir())
        self.assertTrue((root / 'fakeroot-build').is_dir())
        driver.prepare_root(root, {'source': {'a': 2}, 'toolchain': 't2'})
        self.assertFalse((root / 'obj').exists())
        self.assertFalse((root / 'platform').exists())
        self.assertFalse((root / 'fakeroot-build').exists())
        self.assertEqual(json.loads((root / 'build-config.json').read_text()), {'source': {'a': 2}, 'toolchain': 't2'})

    def test_kext_header_scope_and_digest(self):
        for name in driver.KEXT_HEADERS:
            header = self.root / name / 'input.h'
            header.parent.mkdir(parents=True)
            header.write_text(name)
        digest = driver.tree_digest(self.root, driver.KEXT_HEADERS)
        (self.root / 'unrelated').write_text('outside the include sets')
        self.assertEqual(digest, driver.tree_digest(self.root, driver.KEXT_HEADERS))
        (self.root / 'inc-hid/input.h').write_text('changed')
        self.assertNotEqual(digest, driver.tree_digest(self.root, driver.KEXT_HEADERS))
        (self.root / 'inc-gfx/link.h').symlink_to('../unrelated')
        with self.assertRaisesRegex(ValueError, 'outside the verified header tree'):
            driver.tree_digest(self.root, driver.KEXT_HEADERS)

    def test_native_kext_consumes_explicit_recipe_directory(self):
        recipe_dir = self.root / 'recipes'
        for original, path in (('old.cpp', driver.CPP_RECIPE), ('old.c', driver.C_RECIPE)):
            recipe = recipe_dir / path
            recipe.parent.mkdir(parents=True)
            recipe.write_text(json.dumps({
                'file': original, 'directory': str(self.root),
                'arguments': [sys.executable, 'compile.py', original, '-o', 'old.o', '-MJ', 'ignored.json'],
            }))
        (self.root / 'compile.py').write_text(
            'from pathlib import Path\nimport sys\n'
            'assert "ignored.json" not in sys.argv\n'
            'Path(sys.argv[3]).write_bytes(Path(sys.argv[1]).read_bytes())\n'
        )
        sample = self.root / 'test.c'
        sample.write_text('fixture')
        output = self.root / 'objects'
        compiler = REPO / 'tooling/k27/build-native-kext.py'
        subprocess.run([sys.executable, compiler, 'Test', sample, '--out', 'objects', '--recipe-dir', recipe_dir],
                       cwd=self.root, env=dict(os.environ, PIANO_K27_TREE='/missing'), check=True)
        self.assertEqual((output / 'test.o').read_text(), 'fixture')
        self.assertEqual(json.loads((output / 'objects.json').read_text()), [str(output / 'test.o')])

    def test_the_platform_drivers_use_the_kernels_headers_whatever_kext_sdk_the_caller_has(self):
        seen = []

        def run(*command, env, **kw):
            seen.append(env)
            if '--out' in command:
                obj = Path(command[command.index('--out') + 1])
                obj.mkdir()
                (obj / 'objects.json').write_text('[]')
            else:
                Path(command[command.index('-o') + 1]).write_bytes(b'')

        with mock.patch.multiple(driver, run=run, materialize_pin=mock.Mock()):
            driver.build_platform(self.root, self.root / 'recipes', {'patches': []}, {}, {'PIANO_K27_SDK': '/sdk', 'PATH': '/bin'})
        compiles = [env for env in seen if 'K27_RECIPE_DIR' in env]
        self.assertEqual(len(compiles), len(driver.PLATFORMS))
        for env in compiles:
            self.assertEqual(env, {'PATH': '/bin', 'K27_RECIPE_DIR': str(self.root / 'recipes')})


if __name__ == '__main__':
    unittest.main()
