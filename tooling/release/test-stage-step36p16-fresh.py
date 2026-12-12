#!/usr/bin/env python3
"""Host tests for the Step 3.6.23 carried-unit freshness gate of stage-step36p16.py."""
import contextlib
import io
import json
from pathlib import Path
import plistlib
import runpy
import shutil
import struct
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


DIRECT = 'libpiano_a830_direct.dylib'


def dylib(directory, name='bundles'):
    """A thin arm64e dylib whose install name is the one the plugin links."""
    source = Path(directory) / f'{name}.c'
    source.write_text('int value = 7;\nint twice(void) { return value * 2; }\n')
    out = Path(directory) / f'{name}.dylib'
    subprocess.run(['xcrun', 'clang', '-arch', 'arm64e', '-dynamiclib', '-Wl,-headerpad,0x100',
                    '-install_name', f'@loader_path/{DIRECT}', source, '-o', out], check=True)
    return out


def same_build_otherwise(original, name, install):
    """A copy of ORIGINAL with another install name, re-signed: what the producer stages for the benchmark set."""
    copy = original.with_name(name)
    shutil.copy2(original, copy)
    subprocess.run(['install_name_tool', '-id', install, copy], check=True, capture_output=True)
    subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', copy], check=True, capture_output=True)
    return copy


class SameBuild(unittest.TestCase):
    """dylib_build: the benchmark set's Direct dylib and the bundles' are one build where only the install name,
    the link edit and the signature differ; a changed byte, UUID, symbol or fixup is another build."""

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        root = Path(self.directory.name)
        self.bundles = dylib(root)
        self.bench = same_build_otherwise(self.bundles, 'bench', f'@rpath/{DIRECT}')
        self.first, self.second = G['dylib_build'](self.bundles), G['dylib_build'](self.bench)

    def test_another_install_name_is_the_same_build(self):
        self.assertNotEqual(G['digest'](self.bundles), G['digest'](self.bench))
        self.assertEqual(self.first[1], f'@loader_path/{DIRECT}'.encode())
        self.assertEqual(self.second[1], f'@rpath/{DIRECT}'.encode())
        self.assertEqual(self.first[0], self.second[0])
        self.assertEqual(self.first[2:], self.second[2:])
        self.assertTrue(self.first[3] and self.first[4] and self.first[5])
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', self.bench], check=True)

    def test_the_same_file_is_the_same_build(self):
        self.assertEqual(G['dylib_build'](self.bundles), self.first)
        self.assertEqual(G['dylib_build'](self.bundles)[1], self.first[1])

    def changed(self, where):
        """Flip one byte of the benchmark copy's code, data, UUID or first symbol's name."""
        data = bytearray(self.bench.read_bytes())
        count, = struct.unpack_from('<I', data, 16)
        offset, touched = 32, False
        for _ in range(count):
            cmd, size = struct.unpack_from('<II', data, offset)
            if cmd == 0x1b and where == 'uuid':
                data[offset + 8] ^= 1
                touched = True
            elif cmd == 0x2 and where == 'symbol':
                symoff, nsyms, stroff, _ = struct.unpack_from('<4I', data, offset + 8)
                first, = struct.unpack_from('<I', data, symoff)
                data[stroff + first + 1] ^= 1          # the first symbol's second letter
                touched = nsyms > 0
            elif cmd == 0x19 and where in ('code', 'data'):
                for index in range(struct.unpack_from('<I', data, offset + 64)[0]):
                    section = offset + 72 + 80 * index
                    if data[section:section + 16].rstrip(b'\0') == (b'__text' if where == 'code' else b'__data'):
                        at, = struct.unpack_from('<I', data, section + 48)
                        data[at + (8 if where == 'code' else 0)] ^= 1
                        touched = True
                        break
            offset += size
        assert touched, where
        self.bench.write_bytes(data)
        self.assertEqual(G['dylib_build'](self.bundles), self.first)

    def test_a_changed_byte_uuid_or_symbol_is_another_build(self):
        for where in ('code', 'data', 'uuid', 'symbol'):
            with self.subTest(where=where):
                self.bench = same_build_otherwise(self.bundles, f'bench-{where}', f'@rpath/{DIRECT}')
                self.changed(where)
                third = G['dylib_build'](self.bench)
                self.assertFalse((third[0], *third[2:]) == (self.first[0], *self.first[2:]), where)
        self.changed('code')
        self.assertTrue(G['dylib_build'](self.bench)[0] == self.first[0])   # the UUID outlives a changed byte

    def test_only_a_thin_arm64e_dylib_is_read(self):
        root = Path(self.directory.name)
        with self.assertRaises(AssertionError):
            G['dylib_build'](root / 'bundles.c')
        (root / 'main.c').write_text('int main(void) { return 0; }\n')
        executable = root / 'tool'
        subprocess.run(['xcrun', 'clang', '-arch', 'arm64e', str(root / 'main.c'), '-o', str(executable)], check=True)
        with self.assertRaises(AssertionError):
            G['dylib_build'](executable)
        plain = root / 'arm64.dylib'
        subprocess.run(['xcrun', 'clang', '-arch', 'arm64', '-dynamiclib', str(root / 'bundles.c'), '-o', str(plain)],
                       check=True)
        with self.assertRaises(AssertionError):
            G['dylib_build'](plain)


class Options(unittest.TestCase):
    def run_stager(self, *argv):
        return subprocess.run([sys.executable, '-B', STAGER, *argv, 'p', 'b', 'c', 'o'], capture_output=True, text=True)

    def test_fresh_options_start_at_step_23(self):
        result = self.run_stager('--step', '22', '--step21', 'x', '--rebuild-unit', 'piano-top')
        self.assertEqual(result.returncode, 2)
        self.assertIn('start at Step 3.6.23', result.stderr)

    def test_step_23_needs_pinned_producers(self):
        # The gate refuses a step whose producers are not pinned. Step 3.6.23 is pinned now, so its pins are taken
        # out of the stager's tables for this one call (they are module dictionaries, shared with main()).
        unified, direct = G['UNIFIED_EXECUTABLES'], G['DIRECT_DYLIBS']
        pins = unified.pop(23), direct.pop(23)
        self.addCleanup(lambda: (unified.__setitem__(23, pins[0]), direct.__setitem__(23, pins[1])))
        argv, stderr = sys.argv, io.StringIO()
        sys.argv = [str(STAGER), '--step', '23', '--step22', 'x', 'p', 'b', 'c', 'o']
        try:
            with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as caught:
                G['main']()
        finally:
            sys.argv = argv
        self.assertEqual(caught.exception.code, 2)
        self.assertIn('pin the signed Step 3.6.23', stderr.getvalue())

    def test_step_23_producers_are_pinned_to_the_merge_154_producer(self):
        self.assertEqual(G['UNIFIED_EXECUTABLES'][23], {
            'hybrid': '3241f438d1f68c6f7fbcbdbbd5108bce8ed3b4e0a84a44d151aed2f759222376',
            'pure-direct': '2f4b1e9c9e004a648c83b6fc1370c2fd2edcd17c1ca6669963363783d1c25bf5'})
        self.assertEqual(G['DIRECT_DYLIBS'][23], 'b10e5a79c760825a33d6626bf1c03db97f6920e4312ffad816eecb1af4a74934')
        # DIRECT_SOURCE_23 is the Merge #154 commit this tree descends from.
        self.assertEqual(G['DIRECT_SOURCE_23'], '4aacb16e59601ab27369d472a4bd1ba37bd69b54')
        merged = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor', G['DIRECT_SOURCE_23'], 'HEAD'])
        self.assertEqual(merged.returncode, 0)

    def test_step_24_needs_pinned_producers(self):
        # The same gate for Step 3.6.24: its pins are taken out for this one call only.
        unified, direct = G['UNIFIED_EXECUTABLES'], G['DIRECT_DYLIBS']
        pins = unified.pop(24), direct.pop(24)
        self.addCleanup(lambda: (unified.__setitem__(24, pins[0]), direct.__setitem__(24, pins[1])))
        argv, stderr = sys.argv, io.StringIO()
        sys.argv = [str(STAGER), '--step', '24', '--step23', 'x', 'p', 'b', 'c', 'o']
        try:
            with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as caught:
                G['main']()
        finally:
            sys.argv = argv
        self.assertEqual(caught.exception.code, 2)
        self.assertIn('pin the signed Step 3.6.24', stderr.getvalue())

    def test_step_24_producers_are_pinned_to_the_merge_158_producer(self):
        self.assertEqual(G['UNIFIED_EXECUTABLES'][24], {
            'hybrid': '1339db75c6a62bd92ea6b1a4adb27f0c0700fffb8c438efba3e287d929489ad3',
            'pure-direct': 'db16403bbd80f1f1301445d3a9d8006e36ca89209da237c007af5f84f5799f0f'})
        self.assertEqual(G['DIRECT_DYLIBS'][24], '73d197f390ffbf3562f0b434d4e0f1bdd521f06ba866024283aed3415e4f658b')
        # DIRECT_SOURCE_24 is the Merge #158 commit this tree descends from.
        self.assertEqual(G['DIRECT_SOURCE_24'], '0d747e02438c22232c37167b331817caed6bcc05')
        merged = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor', G['DIRECT_SOURCE_24'], 'HEAD'])
        self.assertEqual(merged.returncode, 0)

    def test_step_25_needs_pinned_producers(self):
        # The same gate for Step 3.6.25: its pins are taken out for this one call only.
        unified, direct = G['UNIFIED_EXECUTABLES'], G['DIRECT_DYLIBS']
        pins = unified.pop(25), direct.pop(25)
        self.addCleanup(lambda: (unified.__setitem__(25, pins[0]), direct.__setitem__(25, pins[1])))
        argv, stderr = sys.argv, io.StringIO()
        sys.argv = [str(STAGER), '--step', '25', '--step23', 'x', 'p', 'b', 'c', 'o']
        try:
            with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as caught:
                G['main']()
        finally:
            sys.argv = argv
        self.assertEqual(caught.exception.code, 2)
        self.assertIn('pin the signed Step 3.6.25', stderr.getvalue())

    def test_step_25_producers_are_pinned_to_the_merge_168_producer(self):
        self.assertEqual(G['UNIFIED_EXECUTABLES'][25], {
            'hybrid': '52bfab33fe6d3f031067885effcceb7b065c62cfc459e25afa8f1802ec0c1723',
            'pure-direct': 'e9457571248df518f2d424689dc49354d7b3839e34fe1f1ee9e5ae9ac49de7ef'})
        self.assertEqual(G['DIRECT_DYLIBS'][25], 'b70037ad452030078d937f974b178d9928739d70279d3987fe6dc845463ec7dc')
        # DIRECT_SOURCE_25 is the Merge #168 commit this tree descends from.
        self.assertEqual(G['DIRECT_SOURCE_25'], '3e1b9ff2b56babf81f1d4e7292958c587e002f62')
        merged = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor', G['DIRECT_SOURCE_25'], 'HEAD'])
        self.assertEqual(merged.returncode, 0)

    def test_step_25_takes_the_installed_step_3_6_23_not_step_3_6_24(self):
        # Step 3.6.24 was held at NO-GO and never installed: both units are on Step 3.6.23. Step 3.6.25 therefore
        # reads the installed trust from the Step 3.6.23 kit through --step23, the option Step 3.6.24 takes, and no
        # release reads the Step 3.6.24 kit.
        self.assertEqual(G['INSTALLED_PREDECESSOR'], {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23})
        self.assertNotIn(24, set(G['INSTALLED_PREDECESSOR'].values()))
        source = STAGER.read_text()
        self.assertIn('trust_step = INSTALLED_PREDECESSOR[args.step]', source)
        self.assertNotIn('trust_step = args.step - 1', source)
        refused = '--step23 is required only for Step 3.6.24 and Step 3.6.25'
        for argv, message in (
            (('--step', '25', '--step22', 'x'), '--step22 is required only for Step 3.6.23'),
            (('--step', '25', '--step21', 'x'), '--step21 is required only for Step 3.6.22'),
            (('--step', '25'), refused),
            (('--step', '24'), refused),
            (('--step', '23', '--step22', 'x', '--step23', 'y'), refused),
            (('--step', '25', '--step24', 'x'), 'unrecognized arguments: --step24'),
            (('--step', '26', '--step24', 'x'), "argument --step: invalid choice: '26' (choose from '16', '18', '19', "
                                                  "'20', '21', '22', '23', '24', '25')"),
        ):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)
        # With the Step 3.6.23 kit named, Step 3.6.25 passes every option gate; only the fixture paths stop it.
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, '-B', str(STAGER), '--step', '25', '--step23', 'x',
                                     'p', 'b', 'c', 'o'], cwd=directory, capture_output=True, text=True)
            self.assertTrue((Path(directory) / 'o/ul-s36p25/live').is_dir())
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn('is required only for', result.stderr)
        self.assertNotIn('pin the signed', result.stderr)
        self.assertIn('FileNotFoundError', result.stderr)

    def test_one_disposition_per_unit(self):
        for argv in (('--rebuild-unit', 'u', '--accept-stale', 'u=r'), ('--rebuild-unit', 'u', '--rebuild-unit', 'u'),
                     ('--replace-bundle', 'u=d', '--rebuild-unit', 'u')):
            with self.subTest(argv=argv):
                result = self.run_stager('--step', '23', '--step22', 'x', *argv)
                self.assertEqual(result.returncode, 2)
                self.assertIn('rebuilt, replaced or accepted once', result.stderr)

if __name__ == '__main__':
    unittest.main()
