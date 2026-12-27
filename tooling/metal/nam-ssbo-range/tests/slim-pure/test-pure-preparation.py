#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""build-installed-lineage.sh prepares Pure without the Hybrid bridge's translator, and Hybrid as before.

    test-pure-preparation.py                                     # stand-in translator, a few seconds
    DIRECT_A830_TRANSLATOR_GIT=REPO test-pure-preparation.py     # also the pinned inputs (3.5 GB in TMPDIR)

The preparers run from a copy of the tree, so a test can damage an input. In the copy the bridge builder answers
--check-inputs and records a build, and the pinned test records the relink: nothing is compiled.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[5]
METAL = 'tooling/metal'
NAM = METAL + '/nam-ssbo-range'
PATCHES = NAM + '/source/bridge-inputs/patches'
TRANSLATOR = os.environ.get('DIRECT_A830_TRANSLATOR_GIT')

RECORD_BUILD = '''import json, os, runpy, sys
from pathlib import Path
real = str(Path(__file__).with_name('real-build-metal-bridge.py'))
if '--check-inputs' in sys.argv:
    sys.argv[0] = real
    runpy.run_path(real, run_name='__main__')
else:
    with open(os.environ['CALLS'], 'a') as log:
        log.write(json.dumps(['bridge', *sys.argv[1:]]) + '\\n')
'''
RECORD_RELINK = '''#!/bin/bash
python3 -c 'import json, sys; print(json.dumps(["relink", *sys.argv[1:]]))' "$@" >> "$CALLS"
'''
# relink-plugin.sh up to the link: clang lists what a source reads, ld records its arguments and stops the script.
RECORD_XCRUN = '''#!/bin/bash
real=/usr/bin/xcrun
[ "$1" != --sdk ] || [ "$3" = --show-sdk-path ] || shift 2
case $1 in
    clang++)
        shift; args=()
        while [ $# -gt 0 ]; do
            if [ "$1" = -o ]; then out=$2; shift 2; else args+=("$1"); shift; fi
        done
        "$real" clang++ "${args[@]}" -M -MF "$DEPS/$(basename "$out").d" && : > "$out" ;;
    metal) echo "$PWD/$6" >> "$DEPS/kernels"; : > "$8" ;;
    metallib) : > "$4" ;;
    ld) printf '%s\\n' "${@:2}" > "$DEPS/ld"; exit 1 ;;
    lipo|strip|install_name_tool) ;;
    *) exec "$real" "$@" ;;
esac
'''


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def names(path):
    return sorted(entry.name for entry in path.iterdir())


class Preparation(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix='slim-pure-')
        cls.addClassCleanup(cls.temp.cleanup)
        cls.base = Path(cls.temp.name).resolve()

    def setUp(self):
        self.dir = self.base / self.id().rsplit('.', 1)[1]
        self.repo = self.dir / 'repo'
        for name in ('tooling/kernel', 'tooling/repro'):   # build-kernel.py and its module: the tree digests
            shutil.copytree(ROOT / name, self.repo / name)
        shutil.copytree(ROOT / NAM, self.repo / NAM, symlinks=True, ignore=shutil.ignore_patterns('host', 'tests'))
        shutil.copy(ROOT / METAL / 'build-metal-bridge.py', self.repo / METAL / 'real-build-metal-bridge.py')
        (self.repo / METAL / 'build-metal-bridge.py').write_text(RECORD_BUILD)
        relink = self.repo / METAL / 'c179/relink-plugin.sh'
        relink.parent.mkdir()
        relink.write_text(RECORD_RELINK)
        relink.chmod(0o755)
        self.calls = self.dir / 'calls'

    def prepare(self, mode, c179, out, *rest):
        return subprocess.run(['bash', self.repo / NAM / 'build-installed-lineage.sh', mode, c179, out, *rest],
                              env={**os.environ, 'CALLS': str(self.calls)}, text=True, capture_output=True)

    def tree_digest(self, path):
        return subprocess.check_output([sys.executable, '-B', self.repo / 'tooling/kernel/build-kernel.py',
                                        '--hash-tree', path], text=True).strip()

    def assertPrepared(self, run):
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


class StandIn(Preparation):
    """The pinned c179 manifest over a translator and an adapter of one file each."""

    def setUp(self):
        super().setUp()
        self.c179 = self.dir / 'c179'
        shutil.copytree(ROOT / METAL / 'c179/bridge-inputs', self.c179 / 'bridge-inputs')
        for name in ('translator', 'adapter', 'frontend', 'piano'):
            (self.c179 / 'work' / name).mkdir(parents=True)
            (self.c179 / 'work' / name / 'one').write_text(name + '\n')
        (self.c179 / 'release').write_text('c179\n')
        manifest = self.c179 / 'bridge-inputs/c179.json'
        data = json.loads(manifest.read_text())
        for name, tree in (('translator', 'translator'), ('native_metal', 'adapter')):
            data[name]['sha256'] = self.tree_digest(self.c179 / 'work' / tree)
        manifest.write_text(json.dumps(data))

    def test_pure_is_two_source_trees_and_a_marker(self):
        out = self.dir / 'out'
        self.assertPrepared(self.prepare('--prepare-direct', self.c179, out))
        self.assertEqual(names(out), ['pure-direct'])
        self.assertEqual(names(out / 'pure-direct'), ['release', 'work'])
        self.assertEqual((out / 'pure-direct/release').read_text(), 'c179\n')
        self.assertEqual(names(out / 'pure-direct/work'), ['frontend', 'piano'])
        for name in ('frontend', 'piano'):
            self.assertEqual((out / 'pure-direct/work' / name).resolve(), self.c179 / 'work' / name)

    def refused(self, damage, message):
        self.assertPrepared(self.prepare('--prepare-direct', self.c179, self.dir / 'before'))
        damage()
        run = self.prepare('--prepare-direct', self.c179, self.dir / 'after')
        self.assertNotEqual(run.returncode, 0)
        self.assertIn(message, run.stderr)
        self.assertFalse((self.dir / 'after/pure-direct').exists())

    def test_a_substituted_active_patch_is_refused(self):
        # build-air.sh compiles this one into the Direct library.
        name = 'fork-0016-specialized-name-links.patch'
        self.assertIn('$lineage/' + name, (ROOT / METAL / 'direct-a830/build-air.sh').read_text())
        patch = self.repo / PATCHES / name
        self.refused(lambda: patch.write_bytes(patch.read_bytes() + b'\n'), f'patch hash mismatch: {name}')

    def test_a_missing_rust_target_is_refused(self):
        self.refused((self.c179 / 'bridge-inputs/arm64e-apple-darwin.json').unlink, 'arm64e-apple-darwin.json')

    def test_a_changed_c179_translator_is_refused(self):
        self.refused(lambda: (self.c179 / 'work/translator/one').write_text('x'), 'translator tree SHA-256 mismatch')

    def test_a_missing_plugin_tree_is_refused(self):
        self.refused(lambda: shutil.rmtree(self.c179 / 'work/piano'), 'work/piano')


@unittest.skipUnless(TRANSLATOR, 'set DIRECT_A830_TRANSLATOR_GIT to the metal2vulkan repository bundle.sh builds from')
class Pinned(Preparation):
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.c179 = cls.base / 'c179'
        subprocess.run([ROOT / METAL / 'c179/prepare-bridge.sh', 'c179', TRANSLATOR, cls.c179], check=True,
                       stdout=subprocess.DEVNULL)

    def link_inputs(self, root):
        """What relink-plugin.sh --no-vulkan-icd reads and links from ROOT: files by digest, and the ld arguments."""
        tools, deps = self.dir / (root.name + '-bin'), self.dir / (root.name + '-deps')
        tools.mkdir()
        deps.mkdir()
        for name, text in (('xcrun', RECORD_XCRUN), ('codesign', '#!/bin/bash\n')):
            (tools / name).write_text(text)
            (tools / name).chmod(0o755)
        library = self.dir / 'direct/libpiano_a830_direct.dylib'
        library.parent.mkdir(exist_ok=True)
        for path in (library, library.with_name('gpu_bvh.metallib')):
            path.write_bytes(b'')
        env = {k: v for k, v in os.environ.items() if not k.startswith(('PIANO_', 'CCACHE'))}
        run = subprocess.run(['bash', ROOT / METAL / 'c179/relink-plugin.sh', '--no-vulkan-icd', root, library],
                             env={**env, 'PATH': f'{tools}:{env["PATH"]}', 'DEPS': str(deps)}, text=True, capture_output=True)
        self.assertTrue((deps / 'ld').is_file(), run.stdout + run.stderr)
        files = {}
        for listing in deps.glob('*.d'):
            text = listing.read_text().split(':', 1)[1].replace('\\\n', ' ')
            for name in text.split():
                path = Path(name)
                if path.is_relative_to(root):
                    files[listing.name, str(path.relative_to(root))] = digest(path)
                elif path.is_relative_to(ROOT):
                    files[listing.name, str(path)] = digest(path)
        kernels = [(name, digest(Path(name))) for name in (deps / 'kernels').read_text().splitlines()]
        ld = [Path(a).name if a.startswith('/') and '.native-bundle.' in a else a.replace(str(root), 'ROOT')
              for a in (deps / 'ld').read_text().splitlines()]
        return files, kernels, ld

    def test_pure_links_what_c179_itself_links(self):
        out = self.dir / 'out'
        self.assertPrepared(self.prepare('--prepare-direct', self.c179, out))
        self.assertEqual(names(out), ['pure-direct'])
        files, kernels, ld = self.link_inputs(out / 'pure-direct')
        self.assertEqual((files, kernels, ld), self.link_inputs(self.c179))
        self.assertIn(('plugin.o.d', 'build/plugin/plugin.mm'), files)
        self.assertIn(('direct-metal.o.d', 'build/plugin/DirectSourceCompiler.inc'), files)
        self.assertEqual([Path(name).name for name, _ in kernels], ['DirectScanoutKernels.metal'])
        self.assertEqual([a.rsplit('/', 1)[1] for a in ld if a.endswith(('.o', '.a')) or a.startswith('ROOT/build')],
                         ['plugin.o', 'direct-failure-accounting.o', 'direct-metal.o'])
        self.assertEqual([a for a in ld if a.endswith('.dylib')], ['libpiano_a830_direct.dylib'])

    def test_hybrid_gets_the_installed_lineage(self):
        out = self.dir / 'out'
        self.assertPrepared(self.prepare('--piano-direct', self.c179, out, 'DYLIB', 'ICD'))
        self.assertEqual(names(out), ['adapter', 'bridge-manifest.json', 'hybrid', 'pure-direct', 'translator'])
        check = subprocess.run([sys.executable, '-B', self.repo / METAL / 'real-build-metal-bridge.py',
                                out / 'bridge-manifest.json', '--check-inputs'], text=True, capture_output=True)
        self.assertPrepared(check)
        self.assertEqual(names(out / 'pure-direct/work'), ['frontend', 'piano'])
        calls = [json.loads(line) for line in self.calls.read_text().splitlines()]
        self.assertEqual([call[0] for call in calls], ['bridge', 'relink', 'relink'])
        self.assertEqual(calls[0][1:3], [str(out / 'bridge-manifest.json'), str(out / 'bridge.a')])
        self.assertEqual(calls[1][1:], [str(out / 'hybrid'), str(out / 'bridge.a'), 'DYLIB', 'ICD'])
        self.assertEqual(calls[2][1:], ['--no-vulkan-icd', str(out / 'pure-direct'), 'DYLIB'])


if __name__ == '__main__':
    unittest.main()
