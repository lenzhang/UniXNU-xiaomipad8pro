#!/usr/bin/env python3
"""Host tests for the Step 3.6.23 carried-unit freshness gate of stage-step36p16.py."""
import json
from pathlib import Path
import plistlib
import runpy
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
STAGER = HERE / 'stage-step36p16.py'
G = runpy.run_path(str(STAGER), run_name='stage_step36p16_tests')
REPO = G['REPO']
HEAD = subprocess.check_output(['git', '-C', REPO, 'rev-parse', 'HEAD'], text=True).strip()


def compile_macho(directory, name, arch):
    source = Path(directory) / f'{name}.c'
    source.write_text('int main(void) { return 0; }\n')
    out = Path(directory) / name
    subprocess.run(['xcrun', 'clang', '-arch', arch, '-O2', source, '-o', out], check=True)
    return out


def signed_bundle(directory, name='Fixture.driver', arch='arm64e', record=True, commit=HEAD):
    bundle = Path(directory) / name
    (bundle / 'Contents/MacOS').mkdir(parents=True)
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps({
        'CFBundleExecutable': 'Fixture', 'CFBundleIdentifier': 'org.unixnu.test.fixture', 'CFBundlePackageType': 'BNDL'}))
    executable = compile_macho(directory, 'Fixture', arch)
    executable.rename(bundle / 'Contents/MacOS/Fixture')
    subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', bundle], check=True, capture_output=True)
    if record:
        files = {p.relative_to(bundle).as_posix(): G['digest'](p) for p in sorted(bundle.rglob('*')) if p.is_file()}
        cdhash = G['identity'](bundle / 'Contents/MacOS/Fixture')['cdhash']
        (Path(directory) / 'build.json').write_text(json.dumps({'bundle': name, 'cdhash': cdhash, 'files': files,
                                                                'commit': commit}))
    return bundle


ROOT = '/Library/Audio/Plug-Ins/HAL/Fixture.driver'
DESTS = [f'{ROOT}/Contents/Info.plist', f'{ROOT}/Contents/MacOS/Fixture', f'{ROOT}/Contents/_CodeSignature/CodeResources']


class Freshness(unittest.TestCase):
    def test_classifies_every_carried_unit(self):
        sources = {'a': ['x.c'], 'b': ['y.c'], 'c': ['z.c'], 'd': ['w.c']}
        changed = {'x.c', 'z.c', 'w.c'}
        report = G['freshness'](['a', 'b', 'c', 'd', 'e'], sources, {'d'}, {'c': 'why'},
                                lambda paths: sorted(set(paths) & changed))
        self.assertEqual(report['stale'], {'a': ['x.c']})
        self.assertEqual(report['fresh'], ['b'])
        self.assertEqual(report['accepted'], {'c': {'reason': 'why', 'changed': ['z.c']}})
        self.assertEqual(report['replaced'], ['d'])
        self.assertEqual(report['unmapped'], ['e'])

    def test_manifest_sources_cover_the_built_tools_without_tests(self):
        sources = G['unit_sources'](REPO / 'configs/userland.toml')
        self.assertIn('tooling/native/piano-top/piano-top.c', sources['piano-top'])
        self.assertIn('tooling/native/piano-top/monitor_parse.h', sources['piano-top'])
        self.assertIn('package/PianoMicNS/PianoMicNS.c', sources['audio-pianomicns'])
        self.assertTrue(any(p.startswith('tooling/native/piano-monitor-app/') for p in sources['piano-monitor-app']))
        self.assertFalse(any('/tests/' in p for paths in sources.values() for p in paths))
        self.assertNotIn('piano-wifi', sources)   # planned units are never staged

    def test_merge_141_and_piano_top_are_stale_against_the_step_3_6_15_freeze(self):
        # The carried Step 3.6.15 bytes predate Merge #141 (PianoMicNS Fluence bypass) and ae9e917ed (piano-top's
        # 4096-byte CPU state buffer): the gate must name both.
        freeze = '548937010ff148e0d0a4838e2ccc1e1ec74e349d'
        sources = G['unit_sources'](REPO / 'configs/userland.toml')
        self.assertIn('package/PianoMicNS/PianoMicNS.c', G['changed_paths'](freeze, sources['audio-pianomicns']))
        self.assertEqual(G['changed_paths'](freeze, sources['piano-top']), ['tooling/native/piano-top/piano-top.c'])
        self.assertEqual(G['changed_paths'](freeze, []), [])

    def test_pairs(self):
        self.assertEqual(G['split_pair']('u=a=b', '--x'), ('u', 'a=b'))
        for bad in ('u', '=v', 'u='):
            with self.assertRaises(SystemExit):
                G['split_pair'](bad, '--x')


class Replacement(unittest.TestCase):
    def test_bundle_root(self):
        self.assertEqual(G['bundle_root'](DESTS), ROOT)
        with self.assertRaises(SystemExit):
            G['bundle_root']([*DESTS, '/usr/local/bin/x'])
        with self.assertRaises(SystemExit):
            G['bundle_root']([*DESTS, '/Applications/Other.app/Contents/Info.plist'])

    def test_signed_bundle_with_record_replaces_every_member(self):
        with tempfile.TemporaryDirectory() as directory:
            bundle = signed_bundle(directory)
            new = G['bundle_replacement']('audio-fixture', DESTS, bundle)
            self.assertEqual(sorted(new), sorted(DESTS))
            self.assertEqual(new[DESTS[1]], (bundle / 'Contents/MacOS/Fixture').read_bytes())

    def test_bundle_refusals(self):
        with tempfile.TemporaryDirectory() as directory:
            bundle = signed_bundle(directory, record=False)
            with self.assertRaisesRegex(SystemExit, 'no build.json'):
                G['bundle_replacement']('audio-fixture', DESTS, bundle)
        with tempfile.TemporaryDirectory() as directory:
            bundle = signed_bundle(directory, commit='0' * 40)
            with self.assertRaisesRegex(SystemExit, 'not in this tree'):
                G['bundle_replacement']('audio-fixture', DESTS, bundle)
        with tempfile.TemporaryDirectory() as directory:
            bundle = signed_bundle(directory)
            with self.assertRaisesRegex(SystemExit, 'not the carried rows'):
                G['bundle_replacement']('audio-fixture', DESTS[:2], bundle)
            with self.assertRaisesRegex(SystemExit, 'is not'):
                G['bundle_replacement']('audio-fixture', [d.replace('Fixture.driver', 'Other.driver') for d in DESTS],
                                        bundle)
            (bundle / 'Contents/MacOS/Fixture').write_bytes((bundle / 'Contents/MacOS/Fixture').read_bytes() + b'\0')
            with self.assertRaises((SystemExit, subprocess.CalledProcessError, AssertionError)):
                G['bundle_replacement']('audio-fixture', DESTS, bundle)

    def test_replacement_keeps_the_architecture(self):
        with tempfile.TemporaryDirectory() as directory:
            arm64 = compile_macho(directory, 'a', 'arm64').read_bytes()
            arm64e = compile_macho(directory, 'e', 'arm64e').read_bytes()
            G['check_replacement']('/usr/local/bin/a', arm64, arm64)
            with self.assertRaisesRegex(SystemExit, 'architectures'):
                G['check_replacement']('/usr/local/bin/a', arm64, arm64e)
            with self.assertRaisesRegex(SystemExit, 'both Mach-Os'):
                G['check_replacement']('/usr/local/bin/a', arm64, b'#!/bin/sh\n')

    def test_rebuild_requires_the_carried_destinations(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaisesRegex(SystemExit, 'not a ready unit'):
                G['rebuild_replacement']('no-such-unit', ['/usr/local/bin/x'], Path(directory))
            with self.assertRaisesRegex(SystemExit, 'the carried rows are'):
                G['rebuild_replacement']('piano-top', ['/usr/local/bin/piano-top', '/usr/local/bin/extra'],
                                         Path(directory))


class Options(unittest.TestCase):
    def run_stager(self, *argv):
        return subprocess.run([sys.executable, '-B', STAGER, *argv, 'p', 'b', 'c', 'o'], capture_output=True, text=True)

    def test_fresh_options_start_at_step_23(self):
        result = self.run_stager('--step', '22', '--step21', 'x', '--rebuild-unit', 'piano-top')
        self.assertEqual(result.returncode, 2)
        self.assertIn('start at Step 3.6.23', result.stderr)

    def test_step_23_needs_pinned_producers(self):
        result = self.run_stager('--step', '23', '--step22', 'x')
        self.assertEqual(result.returncode, 2)
        self.assertIn('pin the signed Step 3.6.23', result.stderr)

    def test_one_disposition_per_unit(self):
        for argv in (('--rebuild-unit', 'u', '--accept-stale', 'u=r'), ('--rebuild-unit', 'u', '--rebuild-unit', 'u'),
                     ('--replace-bundle', 'u=d', '--rebuild-unit', 'u')):
            with self.subTest(argv=argv):
                result = self.run_stager('--step', '23', '--step22', 'x', *argv)
                self.assertEqual(result.returncode, 2)
                self.assertIn('rebuilt, replaced or accepted once', result.stderr)

if __name__ == '__main__':
    unittest.main()
