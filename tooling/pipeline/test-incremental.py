#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The incremental layers: bundle keys, the userland unit cache and the ccache wrapper."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from importlib.machinery import SourceFileLoader
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
ENV = {k: v for k, v in os.environ.items() if not k.startswith(('GIT_', 'PIANO_', 'CCACHE_'))}
ENV.update(GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@example.invalid', GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@example.invalid',
           GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1', PYTHONDONTWRITEBYTECODE='1')


def tool(path):
    import importlib.util
    source = (HERE / path) if (HERE / path).is_file() else HERE.parent / 'userland' / path
    loader = SourceFileLoader(f'incremental_{source.stem.replace("-", "_")}', str(source))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


sys.path.insert(0, str(HERE))


class BundleLayers(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='bundle-layers-')
        self.addCleanup(tmp.cleanup)
        self.root = Path(os.path.realpath(tmp.name))
        self.repo = self.root / 'repo'
        self.repo.mkdir()
        self.git('init', '-q', '-b', 'main')
        self.write({
            'tooling/metal/direct-a830/build.sh': 'revision=cecc0e96d7193c72356a31abb0cc589e4fc0415e\n',
            'tooling/metal/direct-a830/build-air.sh': '#!/bin/bash\n',
            'tooling/metal/direct-a830/air/Cargo.toml': '[package]\nname = "air"\n',
            'tooling/metal/direct-a830/air/air.rs': 'pub fn air() {}\n',
            'tooling/metal/direct-a830/mesa-build.patch': 'mesa\n',
            'tooling/metal/direct-a830/mesa-ir3/0001.patch': 'ir3\n',
            'tooling/metal/direct-a830/meson.build': 'project("mesa")\n',
            'tooling/metal/direct-a830/kernels/tiled_mipmaps.metal': 'kernel void tile() {}\n',
            'tooling/metal/direct-a830/engine.cpp': 'int engine;\n',
            'tooling/metal/c179/direct/DirectCompute.inc': '// direct compute\n',
            'tooling/metal/c179/direct/NAMLibraryAir.rs': 'pub fn nam() {}\n',
            'tooling/metal/c179/bridge-inputs/arm64e-apple-darwin.json': '{}\n',
        })
        self.commit('base')
        self.builds = tool('builds.py')

    def write(self, files):
        for name, text in files.items():
            path = self.repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)

    def git(self, *args):
        return subprocess.run(['git', '-C', str(self.repo), *args], check=True, capture_output=True, text=True, env=ENV).stdout.strip()

    def commit(self, message):
        self.git('add', '-A')
        self.git('commit', '-qm', message)
        return self.git('rev-parse', 'HEAD')

    def edit(self, files, message):
        self.write(files)
        return self.commit(message)

    def test_a_direct_source_edit_moves_only_the_direct_layer(self):
        first = self.builds.bundle_layers(self.repo, self.git('rev-parse', 'HEAD'))
        second = self.builds.bundle_layers(self.repo, self.edit({'tooling/metal/direct-a830/engine.cpp': 'int engine = 2;\n'}, 'direct'))
        self.assertNotEqual(first['direct'], second['direct'])
        self.assertEqual((first['rust'], first['mesa'], first['shader']), (second['rust'], second['mesa'], second['shader']))
        third = self.builds.bundle_layers(self.repo, self.edit(
            {'tooling/metal/direct-a830/kernels/tiled_mipmaps.metal': 'kernel void tile() { int x = 1; }\n'}, 'metal'))
        self.assertNotEqual(second['shader'], third['shader'])
        self.assertEqual((second['rust'], second['mesa'], second['direct']), (third['rust'], third['mesa'], third['direct']))
        fourth = self.builds.bundle_layers(self.repo, self.edit({'tooling/metal/direct-a830/mesa-ir3/0001.patch': 'ir3 2\n'}, 'mesa'))
        self.assertNotEqual(third['mesa'], fourth['mesa'])
        self.assertEqual((third['rust'], third['shader'], third['direct']), (fourth['rust'], fourth['shader'], fourth['direct']))
        fifth = self.builds.bundle_layers(self.repo, self.edit({'tooling/metal/direct-a830/air/Cargo.toml': '[package]\nname = "air2"\n'}, 'rust'))
        self.assertNotEqual(fourth['rust'], fifth['rust'])
        self.assertEqual((fourth['mesa'], fourth['shader'], fourth['direct']), (fifth['mesa'], fifth['shader'], fifth['direct']))


class FeatureGateKey(unittest.TestCase):
    """The per-kext compile keys ignore tooling/kc/step36p6-fileset-features.json while collection_key includes it."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='feature-gate-key-')
        self.addCleanup(tmp.cleanup)
        self.root = Path(os.path.realpath(tmp.name))
        self.repo = self.root / 'repo'
        self.repo.mkdir()
        self.git('init', '-q', '-b', 'main')
        self.write({
            'tooling/pipeline/kext-cache.py': (HERE / 'kext-cache.py').read_text(),
            'tooling/pipeline/pipelib.py': (HERE / 'pipelib.py').read_text(),
            'tooling/k27/build-native-one.sh': '#!/bin/bash\ntrue\n',
            'tooling/k27/build-native-image.sh': 'case $k in\n  PianoOne) b=one ;;\nesac\n',
            'tooling/k27/kext/PianoOne.json': '{}\n',
            'package/PianoOne/driver.c': 'int one;\n',
            'tooling/kc/step36p6-fileset-features.json': '{"FastRPC": {"entry": "com.unixnu.driver.PianoFastrpc"}}\n',
            'tooling/kc/kc_layout.py': 'layout = 1\n',
        })
        for args in (['add', '-A'], ['commit', '-qm', 'start']):
            self.git(*args)
        import pipelib
        self.pipelib, self.builds = pipelib, tool('builds.py')
        self.site_path = self.root / 'site.toml'
        self.site_path.write_text(f'repo = "{self.repo}"\nwork = "{self.root}/work"\n')
        self.site = pipelib.Site(self.site_path)

    def write(self, files):
        for name, text in files.items():
            path = self.repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)

    def git(self, *args):
        return subprocess.run(['git', '-C', str(self.repo), *args], check=True, capture_output=True, text=True, env=ENV).stdout.strip()

    def commit(self, files, message):
        self.write(files)
        self.git('add', '-A')
        self.git('commit', '-qm', message)

    def kext_key(self):
        done = subprocess.run([sys.executable, '-B', 'tooling/pipeline/kext-cache.py', 'key', 'PianoOne', 'one'],
                              cwd=self.repo, capture_output=True, text=True, env=ENV, check=True)
        return done.stdout.splitlines()[0]

    def collection_key(self):
        return self.builds.collection_key(self.repo, self.git('rev-parse', 'HEAD'), {'sha256': 'kernel'}, self.site)

    def test_editing_the_feature_manifest_moves_the_collection_key_and_no_kext_key(self):
        kext_before, collection_before = self.kext_key(), self.collection_key()
        self.commit({'tooling/kc/step36p6-fileset-features.json':
                     '{"FastRPC": {"entry": "com.unixnu.driver.PianoFastrpc", "symbols": ["retireRangeSince"]}}\n'},
                    'feature gate')
        self.assertEqual(self.kext_key(), kext_before, 'the feature-gate manifest is not a kext compile input')
        self.assertNotEqual(self.collection_key(), collection_before, 'the collection gate reads the manifest')
        self.commit({'tooling/kc/kc_layout.py': 'layout = 2\n'}, 'layout')
        self.assertNotEqual(self.kext_key(), kext_before, 'other tooling/kc inputs still key every kext')


class UnitCache(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='unit-cache-')
        self.addCleanup(tmp.cleanup)
        self.top = Path(os.path.realpath(tmp.name))
        (self.top / 'src').mkdir()
        self.sdk = ['sdk-1']
        self.stage = tool('stage.py')
        self.stage.D = self.top
        self.stage.toolchain = lambda: self.sdk[0]
        self.write('build.sh', '#!/bin/bash\nset -e\nmkdir -p out\necho "$2" >> history.log\ncp "$1" "$2"\n')
        self.write('src/a.txt', 'a1\n')
        self.write('src/b.txt', 'b1\n')
        patcher = mock.patch.dict(os.environ, {'PIANO_UNIT_CACHE': str(self.top / 'units')}, clear=False)
        patcher.start()
        self.addCleanup(patcher.stop)

    def write(self, name, text):
        path = self.top / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def file(self, name):
        return {'unit': 'tools', 'dest': f'/usr/local/bin/{name}', 'name': name, 'kind': 'file', 'owner': 'root:wheel',
                'mode': '0755', 'build': 'script', 'staged': None, 'sources': [], 'arch': 'arm64', 'min_os': '14.0',
                'cflags': [], 'frameworks': [], 'command': ['bash', 'build.sh', f'src/{name}.txt', f'out/{name}'],
                'output': f'out/{name}', 'inputs': [f'src/{name}.txt', 'build.sh'], 'trust': False, 'on': True}

    def built(self):
        log = self.top / 'history.log'
        return log.read_text().splitlines() if log.is_file() else []

    def test_unchanged_unit_hits_cache_and_a_changed_unit_rebuilds_alone(self):
        a, b = self.file('a'), self.file('b')
        out_a = self.stage.build_file(a, self.top / 'build1')
        out_b = self.stage.build_file(b, self.top / 'build1')
        self.assertEqual(self.built(), ['out/a', 'out/b'])
        self.assertEqual((out_a.read_text(), out_b.read_text()), ('a1\n', 'b1\n'))
        out_a2 = self.stage.build_file(a, self.top / 'build2')
        out_b2 = self.stage.build_file(b, self.top / 'build2')
        self.assertEqual(self.built(), ['out/a', 'out/b'], 'both unchanged files come from the unit cache')
        self.assertEqual((out_a2.read_text(), out_b2.read_text()), ('a1\n', 'b1\n'))
        self.write('src/a.txt', 'a2\n')
        out_a3 = self.stage.build_file(a, self.top / 'build3')
        out_b3 = self.stage.build_file(b, self.top / 'build3')
        self.assertEqual(self.built(), ['out/a', 'out/b', 'out/a'], 'only the changed unit recompiles')
        self.assertEqual((out_a3.read_text(), out_b3.read_text()), ('a2\n', 'b1\n'))
        self.sdk[0] = 'sdk-2'
        self.stage.build_file(a, self.top / 'build4')
        self.stage.build_file(b, self.top / 'build4')
        self.assertEqual(self.built(), ['out/a', 'out/b', 'out/a', 'out/a', 'out/b'], 'a new SDK version misses the cache')
        self.assertTrue(list((self.top / 'units').iterdir()))


class Ccache(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='ccache-test-')
        self.addCleanup(tmp.cleanup)
        self.top = Path(os.path.realpath(tmp.name))
        self.py_dir = self.top / 'py'
        self.py_dir.mkdir()
        (self.py_dir / 'python3').symlink_to(shutil.which('python3'))
        self.fake = self.top / 'fake'
        self.fake.mkdir()
        ccache = self.fake / 'ccache'
        ccache.write_text('#!/bin/sh\necho fake\n')
        ccache.chmod(0o755)
        self.base = f'{self.py_dir}:/usr/bin:/bin'

    def shell(self, path, extra=None):
        env = {k: v for k, v in os.environ.items() if not k.startswith(('PIANO_', 'CCACHE_'))}
        env.update({'PATH': path, **(extra or {})})
        done = subprocess.run(['/bin/bash', '-c', f'. "{HERE / "ccache.sh"}"; printf "%s" "$piano_ccache"'],
                              capture_output=True, text=True, env=env)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout

    def test_wrapper_activates_with_ccache_on_path_and_stays_inactive_without_it(self):
        module = tool('ccache.py')
        self.assertEqual(module.active({'PATH': f'{self.fake}:{self.base}'}), str(self.fake / 'ccache'))
        self.assertEqual(module.wrap(['clang', '-c'], {'PATH': f'{self.fake}:{self.base}'}), [str(self.fake / 'ccache'), 'clang', '-c'])
        self.assertIsNone(module.active({'PATH': self.base}))
        self.assertEqual(module.wrap(['clang'], {'PATH': self.base}), ['clang'])
        self.assertIsNone(module.active({'PATH': f'{self.fake}:{self.base}', 'PIANO_NO_CCACHE': '1'}))
        self.assertEqual(self.shell(f'{self.fake}:{self.base}'), str(self.fake / 'ccache'))
        self.assertEqual(self.shell(self.base), '')
        self.assertEqual(self.shell(f'{self.fake}:{self.base}', {'PIANO_NO_CCACHE': '1'}), '')


if __name__ == '__main__':
    unittest.main()
