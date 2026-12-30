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


class BundleInputs(unittest.TestCase):
    def test_pack_inputs(self):
        inputs = tool('builds.py').BUNDLE_INPUTS
        for path in ('feeds.toml', 'tooling/build/fetch-enhancement-packs.py', 'tooling/update/package.py',
                     'package/PianoA830/adreno830/NativeAdrenoABI.h'):
            self.assertIn(path, inputs)
        for path in inputs:
            self.assertTrue((HERE.parents[1] / path).exists(), path)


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

    def test_every_file_of_an_app_comes_from_one_run_at_one_commit(self):
        """An app's seal covers the commit in its VERSION: a program cached at one commit must not meet the seal of the next."""
        self.write('app.sh', '#!/bin/bash\nset -e\nc=$1/PianoMonitor.app/Contents\nmkdir -p "$c/MacOS" "$c/Resources"\necho run >> history.log\n'
                             'for f in MacOS/PianoMonitor Resources/VERSION; do cat commit src/a.txt > "$c/$f"; done\n')

        def rows():
            return [dict(self.file('a'), name=name.rpartition('/')[2], dest='/Applications/PianoMonitor.app/Contents/' + name,
                         command=['bash', 'app.sh', 'out/app'], output='out/app/PianoMonitor.app/Contents/' + name,
                         inputs=['src/a.txt', 'app.sh']) for name in ('MacOS/PianoMonitor', 'Resources/VERSION')]

        def build(commit, only=slice(None)):
            self.write('commit', commit + '\n')
            self.stage._COMMIT = commit
            return [self.stage.build_file(f, self.top / 'build').read_text() for f in rows()[only]]

        build('one', slice(1))   # stopped after the program
        self.assertEqual(build('two'), ['two\na1\n'] * 2)
        self.assertEqual(self.built(), ['run', 'run'], 'one run makes both files')
        self.assertEqual(build('two'), ['two\na1\n'] * 2)
        self.write('src/a.txt', 'a2\n')
        self.assertEqual(build('two'), ['two\na2\n'] * 2)
        self.assertEqual(self.built(), ['run'] * 3)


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
