#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""land, build, install and release on a scratch repository whose build scripts are stand-ins: no network, no tablet, no Apple input."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from importlib.machinery import SourceFileLoader
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
ENV = {k: v for k, v in os.environ.items() if not k.startswith(('GIT_', 'PIANO_'))}
ENV.update(GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@example.invalid', GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@example.invalid',
           GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1', PYTHONDONTWRITEBYTECODE='1')

SELF_TESTS = '''import subprocess, sys
from pathlib import Path
tests = [str(p) for p in sorted(Path('.').rglob('test-*.sh'))]
if '--list' in sys.argv:
    print('\\n'.join(f'run  sh {t}' for t in tests)); sys.exit()
only = [sys.argv[i + 1] for i, a in enumerate(sys.argv) if a == '--only']
bad = [t for t in tests if any(o in t for o in only) and subprocess.run(['bash', t]).returncode]
print('FAIL ' + ' '.join(bad)) if bad else None
sys.exit(bool(bad))
'''
PRIVACY = '''import subprocess, sys
added = subprocess.run(['git', 'diff', sys.argv[2]], capture_output=True, text=True).stdout
sys.exit('FAIL 1 hit' if 'SECRET' in added else 0)
'''
IMAGE = '''set -e
mkdir -p out/k27/kext out/native-kexts
for k in PianoOne PianoTwo; do
  case $k in PianoOne) b=piano-one ;; PianoTwo) b=piano-two ;; esac
  if python3 -B tooling/pipeline/kext-cache.py get $k $b; then continue; fi
  bash tooling/k27/build-native-$b.sh
  python3 -B tooling/pipeline/kext-cache.py put $k $b
done
'''
BUILDER = '''P=$PWD/package/%s
echo %s >> "$BUILT"
if grep -q broken "$P/driver.cpp"; then echo "Error: %s host tests failed"; exit 1; fi
mkdir -p out/native-kexts/%s; { echo "$PWD"; cat "$P/driver.cpp"; } > out/native-kexts/%s/objects.json
'''


DAILY = '''echo kernel >> "$BUILT"
mkdir -p "$K27_BUILD_ROOT"; cp patches/k27/one.patch "$K27_BUILD_ROOT/kernel"; echo '{}' > "$K27_BUILD_ROOT/kernel.build-record.json"
echo "$K27_BUILD_ROOT/kernel"
'''
BUNDLE = '''grep -q broken feeds.toml && { echo 'Error: shader'; exit 1; }
echo bundle >> "$BUILT"; cp feeds.toml "$1/"
(cd "$1" && shasum -a 256 feeds.toml > SHA256SUMS); git rev-parse HEAD > "$1/SOURCE_COMMIT.txt"
'''


sys.path.insert(0, str(HERE))


def tool(name):
    """A command of this folder as a module."""
    spec = importlib.util.spec_from_loader(f'pipeline_{name}', SourceFileLoader(f'pipeline_{name}', str(HERE / name)))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Scratch(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='pipeline-')
        self.addCleanup(self.tmp.cleanup)
        self.top = Path(os.path.realpath(self.tmp.name))
        self.repo, self.built = self.top / 'repo', self.top / 'built.txt'
        self.built.touch()
        self.repo.mkdir()
        self.git('init', '-q', '-b', 'main')
        files = {'tooling/ci/check-licences.py': '', 'scripts/ci/self-tests.py': SELF_TESTS, 'scripts/ci/privacy-scan.py': PRIVACY,
                 'tooling/k27/build-native-image.sh': IMAGE, 'tooling/k27/render-native-kexts.py': '',
                 'tooling/k27/check-native-kexts.py': '', 'configs/k27-native-kexts.txt': 'PianoOne\nPianoTwo\n',
                 'tooling/kernel/daily-kernel.sh': DAILY, 'patches/k27/one.patch': 'k1\n',
                 'feeds.toml': 's1\n', 'tooling/pipeline/bundle.sh': BUNDLE, 'tooling/thing/test-thing.sh': '! grep -q broken tooling/thing/tool.sh\n',
                 'tooling/thing/tool.sh': 'ok\n', 'docs/a.md': 'one\n', '.gitignore': '/out/\n', 'CHANGELOG.md': '# Log\n\n## [1.0]\n\n- old\n'}
        for name in ('PianoOne', 'PianoTwo'):
            script = 'piano-' + name[5:].lower()
            files[f'package/{name}/driver.cpp'] = '#include "Shared.h"\n' if name == 'PianoOne' else 'two\n'
            files[f'tooling/k27/build-native-{script}.sh'] = (': "$K27_KERNEL"\n' if name == 'PianoTwo' else '') + BUILDER % ((name,) * 5)
            files[f'tooling/k27/kext/{name}.json'] = '{}'
        files['package/PianoLib/Shared.h'] = '// shared\n'
        for name in ('kext-cache.py', 'pipelib.py'):
            files[f'tooling/pipeline/{name}'] = (HERE / name).read_text()
        for name, text in files.items():
            self.write(name, text)
        self.git('add', '-A')
        self.git('commit', '-qm', 'start')
        self.git('checkout', '-q', '--detach')
        self.config = self.top / 'site.toml'
        self.config.write_text(f'repo = "{self.repo}"\nwork = "{self.top}/work"\n[env]\nBUILT = "{self.built}"\n')
        self.seed_kernel()

    def seed_kernel(self):
        import builds
        entry = self.top / 'work/cache/kernel' / builds.kernel_key(self.repo, 'main')
        entry.mkdir(parents=True)
        (entry / 'K.macho').write_text('kernel')
        (entry / 'record.json').write_text(json.dumps({'uuid': 'U', 'sha256': 'S', 'key': entry.name}))

    def write(self, name, text):
        path = self.repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def git(self, *args):
        return subprocess.run(['git', '-C', self.repo, *args], check=True, capture_output=True, text=True, env=ENV).stdout.strip()

    def branch(self, name, files, base='main', message=None):
        self.git('checkout', '-q', '-B', name, base)
        for path, text in files.items():
            self.write(path, text)
        self.git('add', '-A')
        self.git('commit', '-qm', message or f'{name}: change')
        self.git('checkout', '-q', '--detach', 'main')

    def run_tool(self, tool, *args, env=None):
        return subprocess.run([sys.executable, '-B', HERE / tool, *map(str, args)], capture_output=True, text=True,
                              env={**ENV, 'PIANO_PIPELINE_CONFIG': str(self.config), **(env or {})})

    def land(self, *branches, **more):
        done = self.run_tool('land', *branches, **more)
        return done.returncode, done.stdout.splitlines(), done.stderr

    def subjects(self):
        return self.git('log', '--format=%s', 'main').splitlines()


class Land(Scratch):
    def test_green_ones_land_in_order_and_red_ones_stay(self):
        self.branch('a', {'docs/a.md': 'two\n'})
        self.branch('b', {'tooling/thing/tool.sh': 'broken\n'})
        self.branch('c', {'docs/c.md': 'c\n'})
        self.branch('d', {'docs/a.md': 'three\n'})
        before = self.git('rev-parse', 'b')
        code, lines, _ = self.land('a', 'b', 'c', 'd', 'nowhere')
        self.assertEqual(code, 1)
        self.assertEqual([l.split()[0] for l in lines], ['landed', 'red', 'landed', 'red', 'red'])
        self.assertIn('red b: self-tests: ', lines[1])
        self.assertIn('red d: rebase: conflict in docs/a.md', lines[3])
        self.assertIn('no such branch', lines[4])
        self.assertEqual(self.subjects(), ['c: change', 'a: change', 'start'])
        self.assertEqual(self.git('rev-list', '--merges', 'main'), '')
        self.assertEqual(self.git('rev-parse', 'b'), before)

    def test_licence_and_privacy_are_named(self):
        self.branch('p', {'docs/p.md': 'SECRET\n'})
        self.branch('l', {'tooling/ci/check-licences.py': 'raise SystemExit("FAIL no licence")'})
        _, lines, _ = self.land('p', 'l')
        self.assertIn('red p: privacy scan: ', lines[0])
        self.assertIn('red l: licence check: ', lines[1])

    def test_only_kexts_with_changed_inputs_are_built(self):
        self.branch('one', {'package/PianoTwo/driver.cpp': 'two b\n'})
        self.assertEqual(self.land('one')[0], 0)
        self.assertEqual(sorted(self.built.read_text().split()), ['PianoOne', 'PianoTwo'])
        self.built.write_text('')
        self.branch('shared', {'package/PianoLib/Shared.h': '// other\n'})
        self.assertEqual(self.land('shared')[0], 0)
        self.assertEqual(self.built.read_text().split(), ['PianoOne'], 'PianoOne includes the header, PianoTwo does not')
        self.built.write_text('')
        self.branch('doc', {'docs/x.md': 'x\n'})
        self.assertEqual(self.land('doc')[0], 0)
        self.assertEqual(self.built.read_text(), '')
        self.branch('bad', {'package/PianoTwo/driver.cpp': 'broken\n'})
        code, lines, _ = self.land('bad')
        self.assertEqual(code, 1)
        self.assertIn('red bad: kexts: ', lines[0])
        self.assertIn('PianoTwo host tests failed', lines[0])

    def test_the_checkout_that_has_the_trunk_follows(self):
        self.branch('a', {'docs/a.md': 'two\n'})
        self.git('checkout', '-q', 'main')
        self.assertEqual(self.land('a')[0], 0)
        self.assertEqual((self.repo / 'docs/a.md').read_text(), 'two\n')
        self.assertEqual(self.git('status', '--porcelain'), '')

    def test_an_exported_git_dir_does_not_reach_another_repository(self):
        other = self.top / 'other'
        subprocess.run(['git', 'init', '-q', '-b', 'main', other], check=True, env=ENV)
        self.branch('a', {'docs/a.md': 'two\n'})
        code, _, _ = self.land('a', env={'GIT_DIR': str(other / '.git'), 'GIT_WORK_TREE': str(other)})
        self.assertEqual(code, 0)
        self.assertEqual(self.subjects()[0], 'a: change')
        self.assertFalse((other / '.git/refs/heads/main').exists())

    def test_queue(self):
        queue = self.top / 'queue'
        queue.mkdir()
        self.branch('claude/x', {'docs/x.md': 'x\n'})
        self.branch('y', {'tooling/thing/tool.sh': 'broken\n'})
        (queue / 'job-x.done').write_text('claude/x\n')
        (queue / 'y.done').touch()
        self.assertEqual(self.run_tool('land', '--queue', queue, '--once').returncode, 0)
        self.assertEqual(self.subjects(), ['claude/x: change', 'start'])
        self.assertTrue((queue / 'landed/job-x').is_file())
        self.assertIn('red y: self-tests', (queue / 'red/y').read_text())
        self.assertEqual(list(queue.glob('*.done')), [])


class Build(Scratch):
    """The real steps up to the link; the checks of a linked collection and the kits, which need Apple's bytes, are stand-ins."""
    def setUp(self):
        super().setUp()
        import builds
        import pipelib
        self.build, self.builds = tool('build'), builds
        with open(self.config, 'a') as config:
            config.write('[pads.pad1]\n[pads.pad2]\n')

        def pack(site, src, kernel, record, bundle, out, logs):
            out.mkdir(parents=True)
            (out / f'{builds.KIT_KC}.bin').write_text(kernel.read_text() + ''.join(
                p.read_text().split('\n', 1)[1] for p in sorted((src / 'out/native-kexts').rglob('objects.json'))))
            (out / builds.KIT_KERNEL).write_text(kernel.read_text())
            (out / 'kc-provenance.json').write_text('{"source_commit": "%s"}' % pipelib.commit_of(src, 'HEAD'))
            (out / 'SHA256SUMS').write_text('')
            return {'natives': 2}

        def kit(site, ready, pad, logs):
            return {'stage_sums_sha256': pipelib.sha256(ready / 'userland/feeds.toml'), 'path': f'tree/out/{pad}'}
        for target, name, stand_in in ((builds, 'pack_collection', pack), (builds, 'kernel_uuid', lambda path: path.read_text().strip()),
                                       (self.build, 'make_kit', kit)):
            patch = mock.patch.object(target, name, stand_in)
            patch.start()
            self.addCleanup(patch.stop)
        environ = mock.patch.dict(os.environ, {**ENV, 'PIANO_PIPELINE_CONFIG': str(self.config)}, clear=True)
        environ.start()
        self.addCleanup(environ.stop)
        self.site = pipelib.Site()

    def commit(self, files):
        self.git('checkout', '-q', 'main')
        for path, text in files.items():
            self.write(path, text)
        self.git('add', '-A')
        self.git('commit', '-qm', 'change')
        self.git('checkout', '-q', '--detach')

    def make(self):
        """(exit status, manifest or None, what was built)"""
        self.built.write_text('')
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            code = self.build.build(self.site, 'main')
        path = self.site.ready / self.git('rev-parse', 'main')[:9] / 'manifest.json'
        return code, json.loads(path.read_text()) if path.is_file() else None, self.built.read_text().split()

    def test_only_the_changed_half_is_built(self):
        self.commit({'patches/k27/one.patch': 'k2\n'})
        code, first, built = self.make()
        self.assertEqual((code, sorted(built)), (0, sorted(['bundle', 'kernel', 'PianoOne', 'PianoTwo'])))
        self.assertEqual(first['changed'], ['kernel', 'collection', 'userland'])
        self.assertEqual(self.make()[2], [], 'a ready commit is not built again')
        self.commit({'package/PianoTwo/driver.cpp': 'two b\n'})
        _, kext, built = self.make()
        self.assertEqual((built, kext['changed']), (['PianoTwo'], ['collection']), 'a kext change never builds the kernel')
        self.assertEqual(kext['previous'], first['commit'][:9])
        self.commit({'feeds.toml': 's2\n'})
        _, userland, built = self.make()
        self.assertEqual((built, userland['changed']), (['bundle'], ['userland']))
        self.commit({'package/PianoA830/Gpu.cpp': 'code\n'})
        self.assertEqual(self.make()[2], [], "the GPU driver's code is not the userland's")
        self.commit({'package/PianoA830/adreno830/NativeAdrenoABI.h': 'abi\n'})
        self.assertEqual(self.make()[2], ['bundle'], 'its headers are')
        self.commit({'docs/a.md': 'two\n'})
        _, doc, built = self.make()
        self.assertEqual((built, doc['changed']), ([], []))
        self.commit({'patches/k27/one.patch': 'k3\n'})
        _, kernel, built = self.make()
        self.assertEqual(built, ['kernel', 'PianoTwo'], 'only PianoTwo is checked against the kernel')
        self.assertEqual(kernel['changed'], ['kernel', 'collection'])

    def test_kernel_keeps_its_persistent_root_across_patch_changes(self):
        root = self.site.work / 'kernel-build'
        root.mkdir(parents=True)
        (root / 'marker').write_text('kept\n')
        logs = self.site.work / 'logs'
        calls = []
        real = self.builds.remove

        def spy(path):
            calls.append(Path(path))
            real(path)

        self.commit({'patches/k27/one.patch': 'k2\n'})
        with mock.patch.object(self.builds, 'remove', side_effect=spy):
            kernel, _ = self.builds.ensure_kernel(self.site, self.repo, self.git('rev-parse', 'main'), logs)
        self.assertNotIn(root, calls, 'a cache miss keeps the persistent build root')
        self.assertEqual((root / 'marker').read_text(), 'kept\n')
        self.assertEqual(kernel.read_text(), 'k2\n')
        self.assertIn(str(root / 'kernel'), (logs / 'kernel.log').read_text())
        self.commit({'patches/k27/one.patch': 'k3\n'})
        calls.clear()
        with mock.patch.object(self.builds, 'remove', side_effect=spy):
            kernel, _ = self.builds.ensure_kernel(self.site, self.repo, self.git('rev-parse', 'main'), logs)
        self.assertNotIn(root, calls)
        self.assertEqual((root / 'marker').read_text(), 'kept\n')
        self.assertEqual(kernel.read_text(), 'k3\n')
        self.assertIn(str(root / 'kernel'), (logs / 'kernel.log').read_text())

    def test_the_manifest_names_every_file_and_this_commit(self):
        import pipelib
        _, manifest, _ = self.make()
        folder = self.site.ready / manifest['commit'][:9]
        self.assertEqual(manifest['commit'], self.git('rev-parse', 'main'))
        self.assertEqual(set(manifest['files']), {p.relative_to(folder).as_posix() for part in ('userland', 'collection')
                                                  for p in (folder / part).rglob('*') if p.is_file()})
        for name, digest in manifest['files'].items():
            self.assertEqual(pipelib.sha256(folder / name), digest)
        self.commit({'docs/a.md': 'two\n'})
        _, manifest, _ = self.make()
        folder = self.site.ready / manifest['commit'][:9]
        self.assertEqual((folder / 'userland/SOURCE_COMMIT.txt').read_text().strip(), manifest['commit'])
        self.assertEqual(json.loads((folder / 'collection/kc-provenance.json').read_text())['source_commit'], manifest['commit'])
        self.assertEqual(self.git('-C', str(folder / 'tree'), 'rev-parse', 'HEAD'), manifest['commit'])

    def test_a_red_build_is_not_ready(self):
        self.commit({'feeds.toml': 'broken\n'})
        code, manifest, _ = self.make()
        self.assertEqual((code, manifest), (1, None))
        self.assertIn('GPU userland: exit 1: Error: shader', next(self.site.ready.glob('*/FAILED')).read_text())
        self.commit({'feeds.toml': 's3\n'})
        self.assertEqual(self.make()[0], 0)

    def test_watch_builds_the_newest_tip(self):
        tips = iter(['one', 'three', 'three'])      # `two` came and went while `one` was built
        built = []
        with mock.patch.object(self.build, 'commit_of', lambda *_: next(tips)), \
                mock.patch.object(self.build.subprocess, 'run', lambda command: built.append(command[-1])), \
                mock.patch.object(self.build.time, 'sleep', lambda _: None), self.assertRaises(StopIteration):
            self.build.watch(self.site)
        self.assertEqual(built, ['one', 'three'])


class Release(Scratch):
    def release(self):
        done = self.run_tool('release')
        return done.returncode, done.stdout.strip()

    def test_a_line_per_landed_feature_and_a_tag_of_the_day(self):
        self.assertEqual(self.release()[0], 1, 'no version yet')
        self.git('tag', 'v20.01.01', 'main')
        self.assertIn('nothing landed since v20.01.01', self.release()[1])
        self.branch('a', {'docs/a.md': 'two\n'}, message='gpu: one thing')
        self.branch('b', {'docs/b.md': 'b\n'}, message='wifi: another thing')
        self.branch('b', {'docs/b.md': 'c\n'}, base='b', message='wifi: and its test')
        self.assertEqual(self.land('a', 'b')[0], 0)
        self.git('checkout', '-q', 'main')
        self.write('docs/d.md', 'd\n')
        self.git('add', '-A')
        self.git('commit', '-qm', 'docs: by hand')
        a, tip = self.git('rev-parse', '--short=9', 'main~3'), self.git('rev-parse', '--short=9', 'main')
        b = self.git('rev-parse', '--short=9', 'main~1')
        day = time.strftime('v%y.%m.%d')
        code, line = self.release()
        self.assertEqual(code, 0, line)
        self.assertEqual(self.git('rev-parse', day), self.git('rev-parse', 'main'))
        self.assertEqual((self.repo / 'CHANGELOG.md').read_text(), f"# Log\n\n## [{day}] — {time.strftime('%Y-%m-%d')}\n\n"
                         f'- gpu: one thing ({a})\n- wifi: another thing (2 commits, {b})\n- docs: by hand ({tip})\n\n## [1.0]\n\n- old\n')
        self.assertEqual(self.subjects()[0], f'release: {day}')
        self.assertIn(f'nothing landed since {day}', self.release()[1])
        self.branch('e', {'docs/e.md': 'e\n'}, message='sound: later')
        self.assertEqual(self.land('e')[0], 0)
        self.assertIn(f'released {day}.1 ', self.release()[1])
        text = self.git('show', 'main:CHANGELOG.md')
        self.assertLess(text.index(f'[{day}.1]'), text.index(f'[{day}]'))
        self.assertEqual(text.count('gpu: one thing'), 1)


class KitOptions(unittest.TestCase):
    """The kit's [kit] recognizeme_dir reaches the release stager only when configured and its path exists."""
    def test_recognizeme_dir_is_forwarded_when_configured_and_present(self):
        kits = tool('kits.py')
        with tempfile.TemporaryDirectory(prefix='kit-addon-') as directory:
            addon = Path(directory) / 'RecognizeMe'
            addon.mkdir()
            self.assertEqual(kits.recognizeme_options({'recognizeme_dir': str(addon)}),
                             ['--recognizeme-dir', str(addon)])
            self.assertEqual(kits.recognizeme_options({'recognizeme_dir': str(Path(directory) / 'missing')}), [])
        self.assertEqual(kits.recognizeme_options({}), [], 'no [kit] recognizeme_dir: nothing forwarded')


class Install(unittest.TestCase):
    """What install does with each answer of its tablet scripts, and with the tablet's lock."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='pipeline-')
        self.addCleanup(self.tmp.cleanup)
        self.top = Path(self.tmp.name)
        self.tool = tool('install')
        self.site = mock.Mock(work=self.top)
        for folder in ('installed', 'smoke', 'kit/metal/NativeAdrenoMetal6.bundle', 'evidence/install'):
            (self.top / folder).mkdir(parents=True)
        self.entry = {'kernel': {'uuid': 'NEW'}, 'stage_sums_sha256': 'S', 'installed_predecessor': {'kernel': {'uuid': 'OLD'}, 'kit': '/old'}}
        self.manifest = {'commit': 'c' * 40, 'kernel': {'sha256': 'k' * 64}}

    def go(self, answers, image=None, desktop=True, wrote=False, extra=None):
        """(good, text, scripts run, lock given back, the kit recorded as installed)"""
        ran, test, calls = [], self, []
        if wrote:
            (self.top / 'evidence/install/install.log').write_text('maint-boot\n')

        class Fake:
            pad, evidence, dry = 'pad1', test.top / 'evidence', False

            def run(self, name, *args, **more):
                ran.append(name)
                calls.append((name, args, more))
                return answers.get(name, 0), name
        with self.tool.Lock(self.top / 'pad1.lock', 'me', 0) as lock:
            good, text = self.tool.on_tablet(self.site, Fake(), lock, None, self.manifest, self.top / 'kit', self.entry, image, desktop)
        record = self.top / 'installed/pad1.json'
        self.calls = calls
        return good, text, ran, not lock.path.exists(), json.loads(record.read_text())['kit'] if record.is_file() else None

    def run_install(self, **options):
        """Run the real install() over stand-ins; (ran scripts, smoke_image calls, calls with their extra env)."""
        ran, images, calls = [], [], []
        self.site = mock.Mock(work=self.top, repo=self.top)
        self.site.build_env.return_value = {}
        self.site.pad.return_value = {'id': 'abcd1234'}
        self.site.section.return_value = {'locks': str(self.top), 'evidence': str(self.top / 'evidence')}
        entry = {'esp': {'image': 'new.img', 'sha256': 'n'}, 'kernel': {'uuid': 'NEW'}, 'new_kernel': True, 'path': 'kit',
                 'stage_sums_sha256': 'S',
                 'installed_predecessor': {'esp': {'image': 'old.img', 'sha256': 'o'}, 'kernel': {'uuid': 'OLD'}, 'kit': '/old'}}
        manifest = {'commit': 'c' * 40, 'kernel': {'sha256': 'k' * 64}, 'pads': {'pad1': entry}}
        folder = self.top / 'ready'
        (folder / 'kit/metal/NativeAdrenoMetal6.bundle').mkdir(parents=True)
        (folder / 'manifest.json').write_text(json.dumps(manifest))

        class Fake:
            pad, evidence, dry = 'pad1', self.top / 'evidence', False

            def run(self, name, *args, **more):
                ran.append(name)
                calls.append((name, args, more))
                return 0, name
        with mock.patch.object(self.tool, 'find', return_value=(folder, manifest)), \
                mock.patch.object(self.tool, 'check', return_value=(folder / 'kit', entry)), \
                mock.patch.object(self.tool, 'ledger', return_value={'image': 'old.img', 'sha256': 'o'}), \
                mock.patch.object(self.tool, 'same_abi', return_value=True), \
                mock.patch.object(self.tool, 'smoke_image', side_effect=lambda *a, **k: images.append((a, k)) or {'image': 'i'}), \
                mock.patch.object(self.tool, 'Tablet', return_value=Fake()):
            self.tool.install(self.site, 'pad1', None, False, **options)
        return ran, images, calls

    def test_default_install_runs_no_ram_smoke_or_rollback(self):
        ran, images, calls = self.run_install()
        self.assertEqual((ran, images), (['install', 'gate'], []), 'the default install boots no RAM image')
        self.assertNotIn('trial', [c[2].get('PIPE_TRIAL') for c in calls])
        (self.top / 'installed/pad1.json').unlink(missing_ok=True)
        self.assertEqual(self.go({'install': 1, 'judge': 1}, wrote=True)[2:], (['install', 'judge'], False, None))
        import shutil
        shutil.rmtree(self.top / 'pad1.lock')
        self.assertEqual(self.go({'gate': 1, 'judge': 1}, wrote=True)[2:4], (['install', 'gate', 'judge'], False))

    def test_ram_trial_90s_is_opt_in(self):
        ran, images, calls = self.run_install(ram_trial=True)
        self.assertEqual((ran, len(images)), (['smoke', 'install', 'gate'], 1))
        self.assertEqual(calls[0][1][:3], ('i', 'NEW', 'OLD'))
        self.assertEqual(calls[0][2].get('PIPE_TRIAL'), 1)

    def test_green(self):
        kit = str(self.top / 'kit')
        self.assertEqual(self.go({})[0::2], (True, ['install', 'gate'], kit))
        good, text, ran, free, _ = self.go({}, image={'image': 'i'})
        self.assertEqual((good, ran, free), (True, ['smoke', 'install', 'gate'], True))
        self.assertTrue((self.top / f"smoke/passed-pad1-{'k' * 16}.json").is_file())
        self.assertEqual(self.calls[0][2].get('PIPE_TRIAL'), 1)
        self.assertIn('desktop not run', self.go({}, image={'image': 'i'}, desktop=False)[1])

    def test_a_red_trial_installs_nothing(self):
        self.assertEqual(self.go({'smoke': 1}, image={'image': 'i'})[2:], (['smoke'], True, None))
        self.assertEqual(self.go({'smoke': 9}, image={'image': 'i'})[2:], (['smoke'], False, None))

    def test_a_refusal_gives_the_lock_back(self):
        good, text, ran, free, kit = self.go({'install': 2})
        self.assertEqual((good, ran, free, kit), (False, ['install'], True, None))
        self.assertIn('REFUSED', text)

    def test_bad_install_is_left_as_it_is(self):
        for wrote in (False, True):
            self.assertEqual(self.go({'install': 1, 'judge': 1}, wrote=wrote)[2:], (['install', 'judge'], False, None))
            import shutil
            shutil.rmtree(self.top / 'pad1.lock')

    def test_usable_after_a_failed_install_waits_for_a_decision(self):
        self.assertEqual(self.go({'install': 1, 'judge': 0}, wrote=True)[2:4], (['install', 'judge'], False))

    def test_a_red_gate_on_a_usable_pad_stays_installed(self):
        good, text, ran, free, kit = self.go({'gate': 1})
        self.assertEqual((good, ran, free, kit), (False, ['install', 'gate', 'judge'], True, str(self.top / 'kit')))
        self.assertEqual(self.go({'gate': 1, 'judge': 1})[2:4], (['install', 'gate', 'judge'], False))

    def test_somebody_elses_lock_is_left_alone(self):
        import pipelib
        (self.top / 'pad1.lock').mkdir()
        (self.top / 'pad1.lock/owner').write_text('another job\n')
        with self.assertRaisesRegex(pipelib.Red, 'held by: another job'):
            self.go({})
        self.assertEqual((self.top / 'pad1.lock/owner').read_text(), 'another job\n')

    def test_private_bootmenu_icons_reach_the_attached_session(self):
        tools = {k: str(self.top / k) for k in ('pssh', 'fastboot', 'console', 'hidlogin', 'upgate', 'secret', 'rows', 'row_base')}
        site = mock.Mock()
        site.section.return_value = tools
        site.pad.return_value = {'id': 'abcd1234'}
        with mock.patch.dict(os.environ, {'PIANO_PRIVATE_BOOTMENU_ICONS': '/private/bootmenu-v4-icons'}):
            tablet = self.tool.Tablet(site, 'pad1', self.top / 'evidence', True)
        self.assertEqual(tablet.env['PIANO_PRIVATE_BOOTMENU_ICONS'], '/private/bootmenu-v4-icons')


class ParallelKexts(unittest.TestCase):
    """The kext builder waves: prerequisites first, dependent kexts after their inputs, independent kexts together, with
    deterministic logs and a cache that is safe when builders run side by side."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='parallel-kexts-')
        self.addCleanup(self.tmp.cleanup)
        self.top = Path(os.path.realpath(self.tmp.name))
        self.logs = self.top / 'logs'
        self.cache = self.top / 'cache'

    def git(self, repo, *args):
        return subprocess.run(['git', '-C', str(repo), *args], check=True, capture_output=True, text=True, env=ENV).stdout.strip()

    def make_repo(self, entries, name='repo'):
        """entries: [(kext, builder, script text)] in the kext list's order."""
        repo = self.top / name
        repo.mkdir(parents=True)
        self.git(repo, 'init', '-q', '-b', 'main')
        # The parallel-cache test copies .git immediately after committing.
        self.git(repo, 'config', 'maintenance.auto', 'false')
        files = {'configs/k27-native-kexts.txt': ''.join(f'{k}\n' for k, _, _ in entries),
                 'tooling/k27/build-native-image.sh': 'case $k in\n' + ''.join(f'  {k}) b={b} ;;\n' for k, b, _ in entries) + 'esac\n',
                 'tooling/pipeline/kext-cache.py': (HERE / 'kext-cache.py').read_text(),
                 'tooling/pipeline/pipelib.py': (HERE / 'pipelib.py').read_text(),
                 '.gitignore': '/out/\n'}
        for kext, builder, text in entries:
            files[f'tooling/k27/build-native-{builder}.sh'] = text
            files[f'tooling/k27/kext/{kext}.json'] = '{}'
            files[f'package/{kext}/driver.c'] = f'/* {kext} */\n'
        for path, text in files.items():
            target = repo / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text)
        self.git(repo, 'add', '-A')
        self.git(repo, 'commit', '-qm', 'start')
        return repo

    def timing(self, name, delay):
        return (f'python3 -c \'import os,time; open(os.environ["EVENTS"],"a").write("start {name} %f\\n" % time.time())\'\n'
                f'sleep {delay}\n'
                f'mkdir -p out/native-kexts/{name}; echo {name} > out/native-kexts/{name}/objects.json\n'
                f'python3 -c \'import os,time; open(os.environ["EVENTS"],"a").write("end {name} %f\\n" % time.time())\'\n')

    def intervals(self, events_file):
        spans = {}
        for line in Path(events_file).read_text().splitlines():
            kind, name, when = line.split()
            spans.setdefault(name, {})[kind] = float(when)
        return {name: (span['start'], span['end']) for name, span in spans.items()}

    def test_prerequisites_then_independent_waves_in_list_order(self):
        import builds
        entries = [('ARMPlatformStandIn', 'standin', self.timing('ARMPlatformStandIn', 0.15)),
                   ('PianoDpu', 'piano-dpu', self.timing('PianoDpu', 0.05)),
                   ('PianoSlow', 'slow', self.timing('PianoSlow', 0.5)),
                   ('PianoFast', 'fast', self.timing('PianoFast', 0.15)),
                   ('PianoA830', 'piano-a830', self.timing('PianoA830', 0.05)),
                   ('NativeGopDisplay', 'gop-display', self.timing('NativeGopDisplay', 0.05)),
                   ('PianoDwc3', 'piano-dwc3', self.timing('PianoDwc3', 0.05))]
        repo = self.make_repo(entries)
        events = self.top / 'events.txt'
        env = {**ENV, 'EVENTS': str(events), 'PIANO_KEXT_CACHE': str(self.cache), 'PIANO_KEXT_JOBS': '4'}
        self.assertEqual(builds.kext_jobs({'PIANO_KEXT_JOBS': '3'}), 3)
        self.assertEqual(builds.kext_jobs({}), min(os.cpu_count() or 8, 16))
        with self.assertRaisesRegex(builds.Red, 'PIANO_KEXT_JOBS'):
            builds.kext_jobs({'PIANO_KEXT_JOBS': 'zero'})
        builds.build_kexts(repo, env, self.logs)
        spans = self.intervals(events)
        self.assertEqual(set(spans), {name for name, _, _ in entries})
        first = spans['ARMPlatformStandIn']
        for name in spans:
            if name != 'ARMPlatformStandIn':
                self.assertLessEqual(first[1], spans[name][0], f'{name} started before the prerequisite ended')
        slow, fast = spans['PianoSlow'], spans['PianoFast']
        self.assertLess(slow[0], fast[1], 'independent wave ran one at a time')
        self.assertLess(fast[0], slow[1], 'independent wave ran one at a time')
        self.assertLessEqual(spans['PianoDpu'][1], spans['NativeGopDisplay'][0], 'NativeGopDisplay needs PianoDpu')
        for before in ('ARMPlatformStandIn', 'PianoA830', 'NativeGopDisplay'):
            self.assertLessEqual(spans[before][1], spans['PianoDwc3'][0], f'PianoDwc3 needs {before}')
        summary = (self.logs / 'kext-builders.log').read_text().splitlines()
        waves = [line.split(': ', 1)[1].split() for line in summary if line.startswith('wave ')]
        self.assertEqual(waves, [['ARMPlatformStandIn'], ['PianoDpu', 'PianoSlow', 'PianoFast', 'PianoA830'],
                                 ['NativeGopDisplay'], ['PianoDwc3']])
        listed = [line.split(' (', 1)[0].strip() for line in summary[summary.index('summary:') + 1:]]
        self.assertEqual(listed, [name for name, _, _ in entries], 'the summary follows the kext list order')

    def test_one_job_runs_every_wave_one_kext_at_a_time(self):
        import builds
        entries = [('PianoSlow', 'slow', self.timing('PianoSlow', 0.1)),
                   ('PianoFast', 'fast', self.timing('PianoFast', 0.1))]
        repo = self.make_repo(entries)
        events = self.top / 'events.txt'
        env = {**ENV, 'EVENTS': str(events), 'PIANO_KEXT_CACHE': str(self.cache), 'PIANO_KEXT_JOBS': '1'}
        builds.build_kexts(repo, env, self.logs)
        spans = sorted(self.intervals(events).values())
        self.assertEqual(len(spans), 2)
        self.assertLessEqual(spans[0][1], spans[1][0], 'PIANO_KEXT_JOBS=1 ran two builders at once')

    def test_side_by_side_builders_keep_their_own_cache_entries_and_hit_them(self):
        import builds
        def script(name, other):
            return (f'echo {name} >> "$BUILT"\n'
                    f'touch "$SYNC/{name}.started"\n'
                    f'i=0; while [ ! -f "$SYNC/{other}.started" ] && [ $i -lt 500 ]; do sleep 0.01; i=$((i+1)); done\n'
                    f'mkdir -p out/native-kexts/{name} out/firmware/{name} out/k27/kext\n'
                    f'echo "{name} objects" > out/native-kexts/{name}/objects.json\n'
                    f'echo "{name} firmware" > out/firmware/{name}/fw.bin\n'
                    f'echo "{{\\"kext\\": \\"{name}\\"}}" > out/k27/kext/{name}.json\n')
        entries = [('PianoOne', 'piano-one', script('PianoOne', 'PianoTwo')),
                   ('PianoTwo', 'piano-two', script('PianoTwo', 'PianoOne'))]
        repo = self.make_repo(entries)
        built, sync = self.top / 'built.txt', self.top / 'sync'
        sync.mkdir()
        built.touch()
        env = {**ENV, 'BUILT': str(built), 'SYNC': str(sync), 'PIANO_KEXT_CACHE': str(self.cache), 'PIANO_KEXT_JOBS': '2'}
        builds.build_kexts(repo, env, self.logs)
        self.assertEqual(sorted(built.read_text().split()), ['PianoOne', 'PianoTwo'])
        for kext, builder in (('PianoOne', 'piano-one'), ('PianoTwo', 'piano-two')):
            found = [e for e in (self.cache / kext).iterdir() if (e / 'files.json').is_file()]
            self.assertEqual(len(found), 1, f'{kext} cache entry')
            record = json.loads((found[0] / 'files.json').read_text())
            other = 'PianoTwo' if kext == 'PianoOne' else 'PianoOne'
            self.assertTrue(record['files'], f'{kext} cached its outputs')
            for relative in record['files']:
                self.assertNotIn(other, relative, 'a side-by-side builder took another kext\'s file')
                self.assertTrue(relative.startswith((f'native-kexts/{kext}/', f'firmware/{kext}/', 'k27/kext/', 'k27/build-native-')),
                                relative)
        shutil.rmtree(repo / 'out')
        built.write_text('')
        env['PIANO_KEXT_JOBS'] = '1'        # the job count is not an input: both entries still hit
        builds.build_kexts(repo, env, self.logs)
        self.assertEqual(built.read_text(), '', 'cache hits skip both builders')
        self.assertEqual((repo / 'out/native-kexts/PianoOne/objects.json').read_text(), 'PianoOne objects\n')
        self.assertEqual((repo / 'out/native-kexts/PianoTwo/objects.json').read_text(), 'PianoTwo objects\n')
        self.assertEqual((repo / 'out/firmware/PianoTwo/fw.bin').read_text(), 'PianoTwo firmware\n')
        self.assertEqual(json.loads((repo / 'out/k27/kext/PianoOne.json').read_text()), {'kext': 'PianoOne'})

    def test_two_checkouts_put_the_same_key_side_by_side(self):
        entries = [('PianoOne', 'piano-one', 'mkdir -p out/native-kexts/PianoOne\n')]
        base = self.make_repo(entries, 'base')
        checkouts = []
        for name in ('one', 'two'):
            target = self.top / name
            shutil.copytree(base, target)
            (target / 'out/kext-cache').mkdir(parents=True)
            (target / 'out/kext-cache/PianoOne.start').write_text('PianoOne')
            time.sleep(0.02)
            (target / 'out/native-kexts/PianoOne').mkdir(parents=True)
            (target / 'out/native-kexts/PianoOne/objects.json').write_text(name + '\n')
            checkouts.append(target)
        env = {**ENV, 'PIANO_KEXT_CACHE': str(self.cache)}
        procs = [subprocess.Popen([sys.executable, '-B', 'tooling/pipeline/kext-cache.py', 'put', 'PianoOne', 'piano-one'],
                                  cwd=target, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                 for target in checkouts]
        for proc in procs:
            out, err = proc.communicate(timeout=60)
            self.assertEqual(proc.returncode, 0, out + err)
        found = [e for e in (self.cache / 'PianoOne').iterdir() if (e / 'files.json').is_file()]
        self.assertEqual(len(found), 1, 'both puts landed in one entry')
        record = json.loads((found[0] / 'files.json').read_text())
        self.assertEqual(list(record['files']), ['native-kexts/PianoOne/objects.json'])
        self.assertIn((found[0] / 'out/native-kexts/PianoOne/objects.json').read_text(), ('one\n', 'two\n'))
        self.assertEqual([e.name for e in (self.cache / 'PianoOne').iterdir() if e.name.endswith('.new')], [])


def module(name, path):
    """A file as a module (no package import side effects)."""
    loader = SourceFileLoader(name, str(path))
    loaded = importlib.util.module_from_spec(importlib.util.spec_from_loader(name, loader))
    loader.exec_module(loaded)
    return loaded


REPO = HERE.parents[1]
WIFI_HEX = '0e0d0e0f1000'


def colons(hex12):
    return ':'.join(hex12[i:i + 2] for i in range(0, 12, 2))


class KitUnitIdentity(unittest.TestCase):
    """kits.ensure_unit_identity: auto-create a pad's identity once, aligned to a configured Wi-Fi source when present."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='kit-identity-')
        self.addCleanup(self.tmp.cleanup)
        self.top = Path(self.tmp.name)
        self.tree = self.top / 'tree'
        (self.tree / 'tooling/identity').mkdir(parents=True)
        for name in ('gen-unit-identity.py', 'unit_identity.py'):
            shutil.copy2(REPO / 'tooling/identity' / name, self.tree / 'tooling/identity' / name)
        self.kits = tool('kits.py')
        self.identity = module('test_unit_identity', REPO / 'tooling/identity/unit_identity.py')
        self.logs = self.top / 'logs'
        self.logs.mkdir()
        self.env = {'PATH': os.environ['PATH'], 'PYTHONDONTWRITEBYTECODE': '1'}
        self.site = type('Site', (), {'repo': self.top / 'repo'})()

    def make(self, serial, extra=None, common=None):
        unit = {'identity': str(self.top / 'home/.config/piano' / serial / 'mac-identity.toml'), **(extra or {})}
        path = self.kits.ensure_unit_identity(self.site, self.tree, 'pad1', unit, common or {}, self.env, self.logs)
        return Path(unit['identity']), path

    def test_creates_mode_0600_identity_once_and_reuses_it(self):
        path, returned = self.make('a1b2c3d4')
        self.assertEqual(returned, path)
        self.assertEqual(stat_mode(path), 0o600)
        values = self.identity.load(path)
        self.assertEqual(set(values), set(self.identity.KEYS))
        self.assertEqual(len(values['serial-number']), 10)
        self.assertEqual(len(values['mlb-serial-number']), 17)
        self.assertNotIn(int(values['unique-chip-id'], 16), (0, int(self.identity.DEFAULT_ECID, 16)))
        self.assertEqual(int(values['rom'][:2], 16) & 3, 2)
        self.assertNotEqual(int(values['rom'], 16), 0)
        before = path.read_bytes()
        again, _ = self.make('a1b2c3d4')
        self.assertEqual(again, path)
        self.assertEqual(path.read_bytes(), before, 'an existing identity is reused unchanged')
        other, _ = self.make('a1b2c3d5')
        other_values = self.identity.load(other)
        self.assertTrue(all(other_values[key] != values[key] for key in self.identity.KEYS))

    def test_configured_wifi_source_aligns_the_rom(self):
        wifi = self.top / 'wifi-address'
        wifi.write_text(colons(WIFI_HEX) + '\n')
        path, _ = self.make('a1b2c3d7', {'wifi_address_file': str(wifi)})
        self.assertEqual(self.identity.load(path)['rom'], WIFI_HEX)
        # [kit].wifi_address_file works too, and private/wifi-address in the repo is a source when present.
        path, _ = self.make('a1b2c3d8', common={'wifi_address_file': str(wifi)})
        self.assertEqual(self.identity.load(path)['rom'], WIFI_HEX)
        path, _ = self.make('a1b2c3d9')
        self.assertEqual(int(self.identity.load(path)['rom'][:2], 16) & 3, 2)
        repo = self.site.repo
        (repo / 'private').mkdir(parents=True)
        (repo / 'private/wifi-address').write_text(colons(WIFI_HEX) + '\n')
        path, _ = self.make('a1b2c3da')
        self.assertEqual(self.identity.load(path)['rom'], WIFI_HEX)


def stat_mode(path):
    return Path(path).stat().st_mode & 0o777


def adt_fixture(boot_args, serial='TESTSERIAL', mlb='TESTMLB000000000A', rom='0e0d0e0f1000',
                wifi='0e0d0e0f1000', chip='0123456789abcdef', udid=2):
    def node(name, props=(), children=()):
        return [[['name', len(name) + 1, name.encode() + b'\0', None]]
                + [[key, len(value), value, None] for key, value in props], list(children)]
    root = node('device-tree', [('serial-number', serial.encode() + b'\0'), ('mlb-serial-number', mlb.encode() + b'\0')], [
        node('chosen', [('piano-unit-rom', rom.encode() + b'\0'), ('mac-address-wifi0', bytes.fromhex(wifi)),
                        ('unique-chip-id', int(chip, 16).to_bytes(8, 'little'))]),
        node('product', [('udid-version', int(udid).to_bytes(4, 'little'))])])
    return boot_args.serialize(root)


class KitGateIdentity(unittest.TestCase):
    """tooling/pipeline/kit-gate.py: the composed forward ADT carries a per-unit identity (default ECID / ROM mismatch refused)."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='kit-gate-')
        self.addCleanup(self.tmp.cleanup)
        self.top = Path(self.tmp.name)
        self.tree = self.top / 'tree'
        (self.tree / 'out').mkdir(parents=True)
        (self.tree / 'tooling').symlink_to(REPO / 'tooling')
        self.kit = self.tree / 'out/kit'
        scripts = self.kit / 'scripts'
        scripts.mkdir(parents=True)
        for name in ('kit-gate.py',):
            shutil.copy2(REPO / 'tooling/pipeline' / name, scripts / name)
        for name in ('check-gpu-abi-match.py', 'plugin-name.py'):
            shutil.copy2(REPO / 'tooling/k27' / name, scripts / name)
        self.boot_args = module('test_boot_args', REPO / 'tooling/adt/boot_args.py')
        self.check = module('test_check_gpu', REPO / 'tooling/k27/check-gpu-abi-match.py')
        (self.kit / 'KC-test.bin').write_bytes(self.check.named_kc_bytes(6))
        trust = (1).to_bytes(4, 'little') + (8).to_bytes(4, 'little') + (2).to_bytes(4, 'little') + b'\x0f' * 16 + bytes(4)
        (self.kit / 'K-test.macho.trustcache').write_bytes(trust)
        bundle = self.kit / 'metal/NativeAdrenoMetal6.bundle/Contents/MacOS'
        bundle.mkdir(parents=True)
        live = self.kit / 'ul-test/live'
        staging = live / 'staging'
        staging.mkdir(parents=True)
        rows = []
        content = b'\0' * 16 + b'piano-a830-uc-abi=6\0'
        for name in ('NativeAdrenoMetal', 'libpiano_a830_direct.dylib', 'libpiano_a830_compiler.dylib'):
            (bundle / name).write_bytes(content)
            (staging / name).write_bytes(content)
            dest = f'/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle/Contents/MacOS/{name}'
            rows.append({'dest': dest, 'staged': name, 'sha256': hashlib.sha256(content).hexdigest()})
        (live / 'live.json').write_text(json.dumps({'files': rows}))
        self.adt = self.kit / 'inst-s36p92/esp/pad1/k12345678/kernel.macho.adt'
        self.adt.parent.mkdir(parents=True)

    def run_gate(self, adt):
        self.adt.write_bytes(adt)
        return subprocess.run([sys.executable, str(self.kit / 'scripts/kit-gate.py'), str(self.kit)],
                              capture_output=True, text=True)

    def test_a_per_unit_identity_passes(self):
        result = self.run_gate(adt_fixture(self.boot_args))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for line in ('udid_version_2=PASS', 'has_unique_ecid_not_default=PASS', 'has_serial_10=PASS',
                     'has_mlb_17=PASS', 'rom_unicast_ok=PASS', 'rom_matches_wifi0=PASS'):
            self.assertIn(line, result.stdout)

    def test_default_ecid_and_mismatched_rom_are_refused(self):
        result = self.run_gate(adt_fixture(self.boot_args, chip='47554e5941480001'))
        self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
        self.assertIn('has_unique_ecid_not_default=FAIL', result.stdout)
        result = self.run_gate(adt_fixture(self.boot_args, rom='0a0b0c0d0e0f'))
        self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
        self.assertIn('rom_matches_wifi0=FAIL', result.stdout)


class Kits(unittest.TestCase):
    """unit_options on a small tree whose stager only records what it would be asked to drop and add."""

    def test_upgrading_an_older_kit_drops_retired_bluetooth_path1_before_adding_probe(self):
        import kits
        tmp = tempfile.TemporaryDirectory(prefix='kits-')
        self.addCleanup(tmp.cleanup)
        tree = Path(tmp.name) / 'tree'
        for name, text in {
                'tooling/userland/stage.py': '''\
import json, tomllib
from pathlib import Path
RETIRED_BT = 'piano-bluetooth-path1'
STAGER_UNITS = ('gpu-nativeadrenometal',)
def load_manifest(path):
    doc = tomllib.loads(Path(path).read_text())
    return {'units': [{'name': u['name'], 'planned': u.get('status') == 'planned', 'on': True, 'files': []}
                      for u in doc.get('unit', [])]}
def read_staging(staging):
    return json.loads((Path(staging) / 'rows.json').read_text()), {}
''',
                'tooling/release/stage-step36p16.py': '''\
import json, sys
from pathlib import Path
TREE = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TREE / 'tooling/userland'))
import stage
STAGER_UNITS = stage.STAGER_UNITS
def unit_sources(manifest):
    return json.loads((Path(manifest).parent / 'sources.json').read_text())
def changed_paths(freeze, paths):
    return list(paths)
''',
                'configs/userland.toml': 'addons = ["piano-bluetooth-path1"]\n[[unit]]\nname = "piano-bluetooth-firmware"\n',
                'configs/sources.json': '{"piano-bluetooth-path1": ["docs/bluetooth.md"]}\n',
        }.items():
            path = tree / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        git = lambda *a: subprocess.run(['git', '-C', str(tree), *a], check=True, capture_output=True, text=True,
                                        env=ENV).stdout.strip()
        git('init', '-q', '-b', 'main')
        git('add', '-A')
        git('commit', '-qm', 'older kit')
        older = git('rev-parse', 'HEAD')
        (tree / 'configs/userland.toml').write_text('[[unit]]\nname = "piano-bt-probe"\ndefault_on = true\n')
        git('add', '-A')
        git('commit', '-qm', 'new tree')
        head = git('rev-parse', 'HEAD')
        installed = Path(tmp.name) / 'installed'
        (installed / 'ul-s36p92/live/staging').mkdir(parents=True)
        (installed / 'manifest.json').write_text(json.dumps({'source_head': older}))
        row = ['piano-bluetooth-path1', 'file', '1', '0755', 'root', 'wheel', '0' * 64,
               'files/piano-bluetooth-path1/runtime', '/usr/local/libexec/piano-bluetooth-path1', '-']
        (installed / 'ul-s36p92/live/staging/rows.json').write_text(json.dumps([row]))
        saved_path, saved_modules = list(sys.path), {k: sys.modules.get(k) for k in ('stage-step36p16', 'stage')}
        self.addCleanup(lambda: (sys.path.__setitem__(slice(None), saved_path),
                                 [sys.modules.__setitem__(k, v) if v is not None else sys.modules.pop(k, None)
                                  for k, v in saved_modules.items()]))
        options, did, built = kits.unit_options(tree, installed)
        self.assertEqual(options, ['--drop-unit', 'piano-bluetooth-path1', '--add-unit', 'piano-bt-probe'])
        self.assertEqual(did, {'rebuilt': [], 'added': ['piano-bt-probe'], 'dropped': ['piano-bluetooth-path1'], 'old': {}})
        self.assertEqual(built, {'piano-bt-probe': head})
        self.assertFalse(any('piano-bt-probe' in o for o in options[:2]))


if __name__ == '__main__':
    unittest.main()
