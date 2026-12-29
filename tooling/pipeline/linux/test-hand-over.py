#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""How the Linux half and the Mac half of a build meet: a folder made by lane.py, taken over by build-linux, found by `build`.
A small repository and small files stand in for the kernel, the collection and the GPU userland."""
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
sys.path[:0] = [str(HERE.parent), str(HERE)]
import builds
import lane
import pipelib

loader = importlib.machinery.SourceFileLoader('build_linux', str(HERE.parent / 'build-linux'))
build_linux = importlib.util.module_from_spec(importlib.util.spec_from_loader('build_linux', loader))
loader.exec_module(build_linux)


def fill(folder, files):
    for name, text in files.items():
        path = folder / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)


class HandOver(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.top = Path(tmp.name).resolve()
        repo = self.top / 'repo'
        inputs = [p.rstrip('/') for p in builds.KEXT_INPUTS]
        fill(repo, {(p if '.' in Path(p).name else p + '/file'): p for p in inputs})
        fill(repo, {'tooling/pipeline/linux/mac-suites.sh': 'echo run >> "$SUITES"\n'})
        for command in (['init', '-q'], ['add', '-A'], ['-c', 'user.name=t', '-c', 'user.email=t@example.invalid', 'commit', '-qm', 'one']):
            subprocess.run(['git', '-C', repo, *command], check=True, env=GIT_ENV)
        self.repo, self.commit = repo, pipelib.commit_of(repo, 'HEAD')
        self.linux, self.mac = self.computer('linux'), self.computer('mac')
        self.folder = self.linux_build()
        quiet = contextlib.redirect_stderr(io.StringIO())
        quiet.__enter__()
        self.addCleanup(quiet.__exit__, None, None, None)

    def computer(self, name):
        """The same input file under another path, as on another computer."""
        fill(self.top / name, {'base.kc': 'base', 'site.toml': f'''repo = "{self.repo}"
work = "{self.top}/{name}/work"
env = {{ SUITES = "{self.top}/{name}/suites" }}
collection_env = {{ KC_LINE = "k273", KC_BASE = "{self.top}/{name}/base.kc" }}
'''})
        return pipelib.Site(self.top / name / 'site.toml')

    def linux_build(self):
        site = self.linux
        src = site.tree('build', self.commit)
        self.build_outputs(site, src, None, None)
        key = builds.kernel_key(src, self.commit, self.linux)
        entry = site.cache / 'kernel' / key
        fill(entry, {'K.macho': 'kernel'})
        pipelib.write_json(entry / 'record.json', {'key': key, 'sha256': pipelib.sha256(entry / 'K.macho'), 'uuid': 'U', 'seconds': 1})
        out = self.top / 'handed'
        lane.collect(site, src, self.commit, entry / 'K.macho', {'kernel': 1}, out)
        return out

    @staticmethod
    def build_outputs(site, src, kernel, logs, **extra):
        fill(src / 'out', {'k27/kc-k27-native.bin': 'collection', 'k27/kc-k27-native.natives.json': '[]', 'k27/kext/A.json': '{}',
                           'firmware/a/b.mbn': 'fw', 'native-kexts/A/a.o': 'object'})
        return 1

    @staticmethod
    def packed(site, src, kernel, record, bundle, out, logs):
        """What pack_collection leaves, from the same parts of out/."""
        pipelib.remove(out)
        fill(out, {'KC': (src / 'out/k27/kc-k27-native.bin').read_text(), 'K': Path(kernel).read_text(),
                   'firmware': (src / 'out/firmware/a/b.mbn').read_text(), 'kc-provenance.json': json.dumps({'kernel': record['uuid']})})
        (out / 'SHA256SUMS').write_text(''.join(f'{pipelib.sha256(p)}  {p.name}\n' for p in sorted(out.iterdir()) if p.name != 'SHA256SUMS'))
        return {'natives': 1}

    def take(self, site):
        with mock.patch.multiple(builds, ensure_bundle=lambda *a: self.top, pack_collection=self.packed):
            return build_linux.take(site, self.folder)

    def resum(self):
        lane.write_sums(self.folder)

    def test_build_finds_both_halves_and_builds_nothing(self):
        self.assertEqual(self.take(self.mac), self.commit)
        self.assertEqual((self.top / 'mac/suites').read_text(), 'run\n')
        logs = self.top / 'logs'
        with mock.patch.multiple(builds, run_logged=mock.Mock(side_effect=AssertionError('built again')), lane=mock.Mock(side_effect=AssertionError('linked again'))):
            entry, record = builds.ensure_collection(self.mac, self.commit, self.top, logs)
        for line in (entry / 'SHA256SUMS').read_text().splitlines():
            digest, name = line.split('  ')
            self.assertEqual(pipelib.sha256(entry / name), digest)
        # The same entry as a build on the Mac alone from the same bytes, but for the line that says who compiled it.
        alone = self.computer('alone')
        kernel = alone.cache / 'kernel' / record['key']
        fill(kernel, {name: (self.folder / 'kernel' / name).read_text() for name in ('K.macho', 'record.json')})
        with mock.patch.multiple(builds, lane=self.build_outputs, check_native=mock.Mock(), pack_collection=self.packed):
            other, _ = builds.ensure_collection(alone, self.commit, self.top, logs)
        self.assertEqual(entry.name, other.name)
        self.assertEqual({p.name for p in entry.iterdir()}, {p.name for p in other.iterdir()})
        for name in ('KC', 'K', 'firmware'):
            self.assertEqual((entry / name).read_bytes(), (other / name).read_bytes())
        self.assertEqual(json.loads((entry / 'kc-provenance.json').read_text()).keys() - json.loads((other / 'kc-provenance.json').read_text()).keys(), {'built_on'})

    def refused(self, why):
        with self.assertRaisesRegex(pipelib.Red, why):
            self.take(self.mac)
        self.assertFalse((self.mac.cache / 'kernel').exists())

    def test_a_damaged_folder_is_refused(self):
        (self.folder / 'out/k27/kc-k27-native.bin').write_text('collectiom')
        self.refused('damaged: out/k27/kc-k27-native.bin')

    def test_an_incomplete_folder_is_refused(self):
        (self.folder / 'out/firmware/a/b.mbn').unlink()
        self.refused('differ from SHA256SUMS')

    def test_another_base_collection_is_refused(self):
        (self.top / 'mac/base.kc').write_text('newer')
        self.refused('other inputs: KC_BASE')

    def test_the_kernel_of_another_commit_is_refused(self):
        record = json.loads((self.folder / 'kernel/record.json').read_text())
        pipelib.write_json(self.folder / 'kernel/record.json', {**record, 'key': 'f' * 24})
        self.resum()
        self.refused('is not the one of')

    def test_a_build_without_a_collection_hands_nothing_over(self):
        src = self.linux.work / 'build'
        (src / 'out/k27/kc-k27-native.bin').unlink()
        kernel = next((self.linux.cache / 'kernel').glob('*/K.macho'))
        with self.assertRaisesRegex(pipelib.Red, 'left no out/k27/kc-k27-native.bin'):
            lane.collect(self.linux, src, self.commit, kernel, {}, self.folder)


class SelectedBuildKeys(unittest.TestCase):
    """Switching the selected macOS build (K273_PINS / selected KC) must move both the kernel and the kext stamps."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.top = Path(tmp.name).resolve()
        self.repo = self.top / 'repo'
        inputs = [p.rstrip('/') for p in builds.KEXT_INPUTS]
        fill(self.repo, {(p if '.' in Path(p).name else p + '/file'): p for p in inputs})
        (self.repo / 'tooling/repro/pins.json').write_text('{"build": "26C5035r"}\n')
        for command in (['init', '-q'], ['add', '-A'],
                        ['-c', 'user.name=t', '-c', 'user.email=t@example.invalid', 'commit', '-qm', 'one']):
            subprocess.run(['git', '-C', str(self.repo), *command], check=True, env=GIT_ENV)
        self.commit = pipelib.commit_of(self.repo, 'HEAD')
        self.pins = self.top / 'pins-26c91.json'
        self.pins.write_text('{"build": "26C91"}\n')

    def site(self, name, pins=None, kc=b'kc-default'):
        folder = self.top / name
        folder.mkdir(exist_ok=True)
        kc_path = folder / 'base.kc'
        if not kc_path.exists():
            kc_path.write_bytes(kc)
        env_line = f'K273_PINS = "{pins}"' if pins else ''
        site = folder / 'site.toml'
        site.write_text(f'''repo = "{self.repo}"
work = "{folder}/work"
[env]
{env_line}
[kernel_env]
K273_KC = "{kc_path}"
[collection_env]
KC_LINE = "k273"
KC_BASE = "{kc_path}"
''')
        return pipelib.Site(site)

    def keys(self, site):
        record = {'sha256': 'k' * 64}
        return (builds.kernel_key(self.repo, self.commit, site),
                builds.collection_key(self.repo, self.commit, record, site))

    def test_default_to_26c91_stales_kernel_and_kexts(self):
        default = self.site('default', kc=b'kc-default')
        switched = self.site('26c91', pins=self.pins, kc=b'kc-26C91')
        self.assertNotEqual(self.keys(default)[0], self.keys(switched)[0])
        self.assertNotEqual(self.keys(default)[1], self.keys(switched)[1])

    def test_same_path_pin_and_kc_content_changes_stale_both(self):
        site = self.site('same', pins=self.pins, kc=b'kc-default')
        before = self.keys(site)
        self.pins.write_text('{"build": "26C91", "rev": 2}\n')
        changed_pins = self.keys(site)
        self.assertNotEqual(before[0], changed_pins[0])
        self.assertNotEqual(before[1], changed_pins[1])
        (self.top / 'same' / 'base.kc').write_bytes(b'kc-new')
        changed_kc = self.keys(site)
        self.assertNotEqual(changed_pins[0], changed_kc[0])
        self.assertNotEqual(changed_pins[1], changed_kc[1])


class Check(unittest.TestCase):
    def test_check_lists_what_is_missing_and_changes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            top = Path(tmp) / 'linux'
            with mock.patch.multiple(build_linux, HOME=top, SITE=top / 'config/build-site.toml'):
                self.assertTrue(any(p.startswith('site file:') for p in build_linux.lacks()))
                fill(top, {'config/build-site.toml': f'[inputs]\n"a.dtb" = "{top}/a.dtb"\n[kernel_env]\nBASE = "{top}/base"\n', 'base': ''})
                problems = [p for p in build_linux.lacks() if p.startswith('input:')]
                self.assertEqual(len(problems), 3, problems)      # a.dtb and the two Xcode parts; not BASE, which is there
                fill(top, {'a.dtb': '', 'apple/sdk/x': '', 'apple/iig/x': ''})
                self.assertFalse([p for p in build_linux.lacks() if p.startswith(('input:', 'site file:'))])
            self.assertFalse((Path(tmp) / 'work').exists())


if __name__ == '__main__':
    unittest.main()
