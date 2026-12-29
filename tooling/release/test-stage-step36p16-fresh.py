#!/usr/bin/env python3
"""Host tests for the Step 3.6.23 carried-unit freshness gate of stage-step36p16.py."""
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
STAGER = HERE / 'stage-step36p16.py'
G = runpy.run_path(str(STAGER), run_name='stage_step36p16_tests')
REPO = G['REPO']
HEAD = subprocess.check_output(['git', '-C', REPO, 'rev-parse', 'HEAD'], env=GIT_ENV, text=True).strip()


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


def setUpModule():
    # The stager calls Git in-process when comparing a kit to the current tree.
    environment = patch.dict(os.environ, GIT_ENV, clear=True)
    environment.start()
    unittest.addModuleCleanup(environment.stop)


def pick_rev(local, public):
    r = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor', local, 'HEAD'],
                       env=GIT_ENV, stderr=subprocess.DEVNULL)
    return local if r.returncode == 0 else public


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
        self.assertIn('package/PianoAne/PianoAneControl.h', sources['piano-ane-helper'])
        self.assertIn('tooling/native/npu/anehelper/build-anehelper.sh', sources['piano-ane-helper'])
        self.assertIn('package/PianoFastrpc/PianoFastrpcWire.h', sources['piano-fastrpc-tools'])
        self.assertIn('tooling/native/fastrpc/build-fastrpc.sh', sources['piano-fastrpc-tools'])
        self.assertNotIn('feeds.toml', sources['piano-ane-helper'])
        self.assertNotIn('feeds.toml', sources['piano-fastrpc-tools'])
        self.assertIn('tooling/native/piano-top/piano-top.c', sources['piano-top'])
        self.assertIn('tooling/native/piano-top/monitor_parse.h', sources['piano-top'])
        self.assertIn('package/PianoMicNS/PianoMicNS.c', sources['audio-pianomicns'])
        self.assertTrue(any(p.startswith('tooling/native/piano-monitor-app/') for p in sources['piano-monitor-app']))
        self.assertFalse(any('/tests/' in p for paths in sources.values() for p in paths))
        self.assertNotIn('piano-wifi', sources)   # planned units are never staged

    def test_merge_141_and_piano_top_are_stale_against_the_step_3_6_15_freeze(self):
        # The carried Step 3.6.15 bytes predate Merge #141 (PianoMicNS Fluence bypass) and ae9e917ed (piano-top's
        # 4096-byte CPU state buffer): the gate must name both.
        freeze = pick_rev('548937010ff148e0d0a4838e2ccc1e1ec74e349d', '22847ceca944eecac57267b1c8382bbd20c497ac')
        sources = G['unit_sources'](REPO / 'configs/userland.toml')
        self.assertIn('package/PianoMicNS/PianoMicNS.c', G['changed_paths'](freeze, sources['audio-pianomicns']))
        self.assertEqual(G['changed_paths'](freeze, sources['piano-top']), ['tooling/native/piano-top/piano-top.c'])
        self.assertEqual(G['changed_paths'](freeze, []), [])

    def test_pairs(self):
        self.assertEqual(G['split_pair']('u=a=b', '--x'), ('u', 'a=b'))
        for bad in ('u', '=v', 'u='):
            with self.assertRaises(SystemExit):
                G['split_pair'](bad, '--x')


class RetiredCarried(unittest.TestCase):
    """Retired carried units leave the layer without being named by the old manifest or --drop-unit."""

    @staticmethod
    def row(unit, dest):
        return [unit, 'file', '1', '0755', 'root', 'wheel', 'sha', f'files/{unit}/x', dest, '-']

    def test_piano_bluetooth_path1_leaves_from_the_drop_step_on(self):
        rows = [self.row('piano-bluetooth-path1', '/usr/local/libexec/piano-bt-probe'),
                self.row('pianousb-shell', '/usr/local/libexec/pianousb-shell')]
        self.assertEqual(G['retired_carried_units'](rows, 92), {'piano-bluetooth-path1'})
        self.assertEqual(G['retired_carried_units'](rows, G['DROP_STEP']), {'piano-bluetooth-path1'})
        self.assertEqual(G['retired_carried_units'](rows, G['DROP_STEP'] - 1), set())
        self.assertEqual(G['retired_carried_units'](rows[1:], 92), set())


class AddedUnit(unittest.TestCase):
    """A new manifest unit is appended by --add-unit as one row, with no destination conflict over the carried layer."""

    def test_piano_vm_is_staged_as_one_row_without_a_destination_conflict(self):
        plan = G['stage'].load_manifest(REPO / 'configs/userland.toml')
        unit = next(u for u in plan['units'] if u['name'] == 'piano-vm')
        self.assertEqual([(f['dest'], f['mode'], f['build']) for f in unit['files']],
                         [('/usr/local/bin/piano-vm', '0755', 'script')])
        dests = [f['dest'] for u in plan['units'] if u['name'] != 'piano-vm' for f in u['files']]
        self.assertNotIn('/usr/local/bin/piano-vm', dests)
        with tempfile.TemporaryDirectory() as directory:
            added = G['new_rows'](G['unit_rows']('piano-vm', Path(directory), '--add-unit', check=True))
        rows = [row for row, _ in added]
        self.assertEqual([(r['unit'], r['kind'], r['dest'], r['staged'], r['mode']) for r in rows],
                         [('piano-vm', 'file', '/usr/local/bin/piano-vm', 'files/piano-vm/piano-vm', '0755')])
        self.assertEqual(added[0][1][:4], G['stage'].MACHO)


class StartupHandover(unittest.TestCase):
    """The carried startup rows a release with the two startup helpers leaves out (launchd_handover)."""
    VIEW = '/private/var/ngpu/app-library/LaunchDaemons/'
    HELPER = {'name': 'piano-helper', 'planned': False, 'files': [{'dest': VIEW + 'com.unixnu.piano-system.plist'}]}
    MONITOR = {'name': 'piano-monitor-app', 'planned': False, 'files': [{'dest': '/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor'}]}

    @staticmethod
    def row(unit, kind, dest):
        return [unit, kind, '1', '0644', 'root', 'wheel', 'sha', 'files/old/x', dest, '-']

    def retired(self, rows, units, dropped=()):
        return G['launchd_handover']([self.row(*r) for r in rows], {'units': units}, dropped)

    def test_the_supervisor_layout_leaves_and_every_other_row_stays(self):
        power = {'name': 'piano-power-settings', 'planned': False, 'files': [{'dest': '/usr/local/libexec/piano-power-settings'}]}
        gone = [('piano-system-support', 'file', '/usr/local/libexec/PianoSupport'),
                ('piano-system-support', 'daemon', '/Library/LaunchDaemons/com.unixnu.piano-system-support.plist'),
                ('piano-session-support', 'agent', '/Library/LaunchAgents/com.unixnu.piano-session-support.plist'),
                ('piano-login-front', 'file', '/usr/local/libexec/piano-login-front'),
                ('pianousb-shell', 'daemon', '/Library/LaunchDaemons/com.unixnu.pianousb-shell.plist'),
                ('piano-bluetooth-path1', 'daemon', '/Library/LaunchDaemons/com.unixnu.piano-bluetooth-path1.plist'),
                ('piano-power-settings', 'daemon', '/Library/LaunchDaemons/com.unixnu.piano-power-settings.plist'),
                ('piano-osk', 'file', '/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/com.unixnu.piano-osk-watch.plist')]
        stay = [('piano-power-settings', 'file', '/usr/local/libexec/piano-power-settings'),
                ('piano-bluetooth-path1', 'file', '/usr/local/libexec/piano-bluetooth-start'),
                ('piano-monitor-app', 'file', self.MONITOR['files'][0]['dest'])]
        retired = self.retired(gone + stay, [self.HELPER, self.MONITOR, power])
        self.assertEqual(set(retired), {dest for _, _, dest in gone})
        self.assertTrue(all(entry['reason'] for entry in retired.values()))

    def test_a_job_nothing_replaces_is_refused_unless_its_unit_is_dropped(self):
        other = ('other', 'daemon', '/Library/LaunchDaemons/com.example.other.plist')
        with self.assertRaisesRegex(SystemExit, 'com.example.other'):
            self.retired([other], [self.HELPER])
        self.assertEqual(self.retired([other], [self.HELPER], {'other'}), {})
        with self.assertRaisesRegex(SystemExit, 'piano-gone'):   # a startup job of the installed helpers that the tree lost
            self.retired([('piano-gone', 'file', self.VIEW + 'com.unixnu.piano-gone.plist')], [self.HELPER])

    def test_a_tree_without_the_helpers_retires_nothing_by_itself(self):
        with self.assertRaisesRegex(SystemExit, 'piano-system-support'):
            self.retired([('piano-system-support', 'daemon', '/Library/LaunchDaemons/com.unixnu.piano-system-support.plist')],
                         [self.MONITOR])

    def test_the_recovery_shell_moves_with_its_plist_only(self):
        plan = G['stage'].load_manifest(REPO / 'configs/userland.toml')
        carried = ['/usr/local/libexec/pianousb-shell']
        with tempfile.TemporaryDirectory() as directory:
            [(f, data)] = G['moved_jobs']('pianousb-shell', plan, carried, Path(directory))
            self.assertEqual(f['dest'], self.VIEW + 'com.unixnu.pianousb-shell.plist')
            self.assertEqual(plistlib.loads(data)['Label'], 'com.unixnu.pianousb-shell')
            self.assertEqual(G['moved_jobs']('pianousb-shell', plan, [*carried, f['dest']], Path(directory)), [])


class InstalledKit(unittest.TestCase):
    """The kit a release goes back to (the stager's --installed-kit, the composer's alternate predecessor) is the one its pins name."""

    def test_stage_archive_and_trust_cache_are_bound_to_the_pins(self):
        with tempfile.TemporaryDirectory() as tmp:
            kit = Path(tmp)
            live = kit / 'ul-s36p92/live'
            (live / 'staging').mkdir(parents=True)
            (kit / 'inst-s36p92').mkdir()

            def archive(sums):
                with tarfile.open(live / 'userland-update.tar', 'w') as tar:
                    member = tarfile.TarInfo('userland/SHA256SUMS')
                    member.size = len(sums)
                    tar.addfile(member, io.BytesIO(sums))

            def pin(**wrong):
                digest = lambda name: hashlib.sha256((live / name).read_bytes()).hexdigest()   # noqa: E731
                (live / 'live.json').write_text(json.dumps({'archive_sha256': digest('userland-update.tar')}))
                (kit / 'inst-s36p92/pins.json').write_text(json.dumps({
                    'stage_sums_sha256': digest('staging/SHA256SUMS'), 'archive_sha256': digest('userland-update.tar'),
                    'trust_sha256': digest('kernel.macho.trustcache'), **wrong}))

            (live / 'staging/SHA256SUMS').write_bytes(b'one\n')
            (live / 'kernel.macho.trustcache').write_bytes(b'trust')
            archive(b'one\n')
            pin()
            self.assertEqual(G['installed_userland'](kit, '92'), live)
            for name in ('stage_sums_sha256', 'archive_sha256', 'trust_sha256'):
                with self.subTest(name=name):
                    pin(**{name: '0' * 64})
                    with self.assertRaisesRegex(SystemExit, 'differs from the installed kit pins'):
                        G['installed_userland'](kit, '92')
            archive(b'two\n')
            pin()
            with self.assertRaisesRegex(SystemExit, 'describes a different staging tree'):
                G['installed_userland'](kit, '92')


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
        merged = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor',
                                 pick_rev(G['DIRECT_SOURCE_23'], '2f9164fde532983644386580b219439db15c0c94'), 'HEAD'], env=GIT_ENV)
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
        merged = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor',
                                 pick_rev(G['DIRECT_SOURCE_24'], '68b054122147136aff455808ce0fed233e70546a'), 'HEAD'], env=GIT_ENV)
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
        merged = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor',
                                 pick_rev(G['DIRECT_SOURCE_25'], '560d5f3c4f272ec41f6b35834a439ea26063e3ea'), 'HEAD'], env=GIT_ENV)
        self.assertEqual(merged.returncode, 0)

    def test_step_25_takes_the_installed_step_3_6_23_not_step_3_6_24(self):
        # Step 3.6.24 was held at NO-GO and never installed: both units are on Step 3.6.23. Step 3.6.25 therefore
        # reads the installed trust from the Step 3.6.23 kit through --step23, the option Step 3.6.24 takes, and no
        # release reads the Step 3.6.24 kit.
        self.assertEqual({step: prior for step, prior in G['INSTALLED_PREDECESSOR'].items() if step <= 25},
                         {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23})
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
            (('--step', '93', '--step24', 'x'), "argument --step: invalid choice: '93' (choose from '16', '18', '19', "
                                                  "'20', '21', '22', '23', '24', '25', '26', '27', '28', '29', '30', '31', '32', '33', '34', '35', '36', '37', '38', '39', '40', '41', '42', '43', '44', '45', '46', '47', '48', '49', '50', '51', '52', '53', '54', '55', '56', '57', '58', '59', '60', '61', '62', '63', '64', '65', '66', '67', '68', '69', '70', '71', '72', '73', '74', '75', '76', '77', '78', '79', '80', '81', '82', '83', '84', '85', '86', '87', '88', '89', '90', '91', '92')"),
            (('--step', '26', '--step25', 'x', '--fastrpc-stage', 'f', '--drop-unit', 'u'), '--drop-unit starts at Step 3.6.27'),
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

    def test_step_26_needs_pinned_producers(self):
        # The same gate for Step 3.6.26: its pins are taken out for this one call only.
        unified, direct = G['UNIFIED_EXECUTABLES'], G['DIRECT_DYLIBS']
        pins = unified.pop(26), direct.pop(26)
        self.addCleanup(lambda: (unified.__setitem__(26, pins[0]), direct.__setitem__(26, pins[1])))
        argv, stderr = sys.argv, io.StringIO()
        sys.argv = [str(STAGER), '--step', '26', '--step25', 'x', '--fastrpc-stage', 'f', 'p', 'b', 'c', 'o']
        try:
            with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as caught:
                G['main']()
        finally:
            sys.argv = argv
        self.assertEqual(caught.exception.code, 2)
        self.assertIn('pin the signed Step 3.6.26', stderr.getvalue())

    def test_step_37_ships_no_vulkan(self):
        # Owner 2026-12-15 "remove Vulkan outright": from Step 3.6.37 the GPU unit is the Pure Direct bundle (no Hybrid,
        # no Turnip ICD, no nam-gl-compiler, no separate direct-pure copy, no ICD input record).
        self.assertEqual(G['NO_VULKAN_STEP'], 37)
        self.assertEqual(set(G['UNIFIED_EXECUTABLES'][37]), {'pure-direct'})
        self.assertEqual(G['MACHOS'][:2], ('NativeAdrenoMetal', 'libpiano_a830_direct.dylib'))
        source = (Path(__file__).parent / 'stage-step36p16.py').read_text()
        self.assertIn("source = args.bundle_stage / ('pure-direct' if no_vulkan else 'hybrid' if args.step >= 19 else '') / BUNDLE",
                      source)
        self.assertIn("    if 19 <= args.step < NO_VULKAN_STEP:\n        pure = out / 'metal/pure-direct' / BUNDLE", source)
        self.assertIn("provenance['turnip'] = {'icd': None, 'no_vulkan_step': NO_VULKAN_STEP}", source)
        merged = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor',
                                 pick_rev(G['DIRECT_SOURCE_37'], '319ec8dfa2d4bd8a702cfa46103a96ce822a40a8'), 'HEAD'], env=GIT_ENV)
        self.assertEqual(merged.returncode, 0)

    def test_step_38_is_pad1s_reroll_over_its_installed_step_37(self):
        # pad1's Step 3.6.37 carried the 5bf1e1d04 producer (the unset-constant P0); Step 3.6.38 is the Step 3.6.37 producer
        # as pinned (b224564e6 fixes) over pad1's installed Step 3.6.37, through --step37.
        self.assertEqual((G['DIRECT_SOURCE_38'], G['UNIFIED_EXECUTABLES'][38], G['DIRECT_DYLIBS'][38]),
                         (G['DIRECT_SOURCE_37'], G['UNIFIED_EXECUTABLES'][37], G['DIRECT_DYLIBS'][37]))
        self.assertEqual(G['INSTALLED_PREDECESSOR'][38], 37)
        self.assertGreaterEqual(38, G['NO_VULKAN_STEP'])
        for argv, message in ((('--step', '38'), '--step37 is required only for Step 3.6.38'),
                              (('--step', '38', '--step36', 'x', '--step37', 'y'), '--step36 is required only for Step 3.6.37'),
                              (('--step', '37', '--step36', 'x', '--step37', 'y'), '--step37 is required only for Step 3.6.38')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_39_is_pad1s_reroll_over_its_installed_step_38(self):
        # Step 3.6.39: the claude/next 5cf181e12 producer (Stencil8, formats, J4, staged-bundle retirement, IOSurface use count, coop-fill) over pad1's
        # installed Step 3.6.38, through --step38.
        self.assertEqual(G['DIRECT_SOURCE_39'], '5cf181e121bcac5bb5bb0938c76a5996ad85bb5f')
        self.assertEqual(G['INSTALLED_PREDECESSOR'][39], 38)
        self.assertGreaterEqual(39, G['NO_VULKAN_STEP'])
        self.assertNotEqual(G['UNIFIED_EXECUTABLES'][39], G['UNIFIED_EXECUTABLES'][38])
        for argv, message in ((('--step', '39'), '--step38 is required only for Step 3.6.39'),
                              (('--step', '39', '--step37', 'x', '--step38', 'y'), '--step37 is required only for Step 3.6.38'),
                              (('--step', '38', '--step37', 'x', '--step38', 'y'), '--step38 is required only for Step 3.6.39')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_40_is_pad1s_reroll_over_its_installed_step_39(self):
        # Step 3.6.40: the eed0a4859 producer (claude/next 494d97ad9 + the used_mask VFD fix 480f90bbf) over pad1's
        # installed Step 3.6.39, through --step39.
        self.assertEqual(G['DIRECT_SOURCE_40'], 'eed0a4859082bdced1bbcdfcf51c2f1322e789ef')
        self.assertEqual(G['INSTALLED_PREDECESSOR'][40], 39)
        self.assertGreaterEqual(40, G['NO_VULKAN_STEP'])
        self.assertNotEqual(G['UNIFIED_EXECUTABLES'][40], G['UNIFIED_EXECUTABLES'][39])
        for argv, message in ((('--step', '40'), '--step39 is required only for Step 3.6.40'),
                              (('--step', '40', '--step38', 'x', '--step39', 'y'), '--step38 is required only for Step 3.6.39'),
                              (('--step', '39', '--step38', 'x', '--step39', 'y'), '--step39 is required only for Step 3.6.40')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_41_is_pad1s_reroll_over_step_40(self):
        # Step 3.6.41: the claude/next c9f8d9a24 producer (S36p40's eed0a4859 + writable slots/VFT, dm05 + residency, the
        # syslib harness, generateMipmaps, dm46 counter sets/heaps (no-throw), the PT unbound-slot defaults) over pad1's Step
        # 3.6.40, through --step40.
        self.assertEqual(G['DIRECT_SOURCE_41'], 'c9f8d9a2458cfda6e1b9fca8f1e57609f1150134')
        self.assertEqual(G['INSTALLED_PREDECESSOR'][41], 40)
        self.assertGreaterEqual(41, G['NO_VULKAN_STEP'])
        self.assertNotEqual(G['UNIFIED_EXECUTABLES'][41], G['UNIFIED_EXECUTABLES'][40])
        for argv, message in ((('--step', '41'), '--step40 is required only for Step 3.6.41'),
                              (('--step', '41', '--step39', 'x', '--step40', 'y'), '--step39 is required only for Step 3.6.40'),
                              (('--step', '40', '--step39', 'x', '--step40', 'y'), '--step40 is required only for Step 3.6.41')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_92_is_kc_and_userland_over_installed_step_91(self):
        # Step 3.6.92 (KC + userland): the s92 KC and the v5 Metal / NAM bundle 92b over the installed Step 3.6.91 of either pad.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][92], 91)
        self.assertGreaterEqual(92, G['NO_VULKAN_STEP'])
        with tempfile.TemporaryDirectory() as tmp:
            staged = Path(tmp)
            name = f"pure-direct/{G['BUNDLE']}/Contents/MacOS/NativeAdrenoMetal"
            (staged / 'SHA256SUMS').write_text(f'{"a" * 64}  {name}\n{"b" * 64}  libpiano_a830_direct.dylib\n')
            (staged / 'SOURCE_COMMIT.txt').write_text('c' * 40 + '\n')
            self.assertEqual(G['staged_producer'](staged), ('c' * 40, {'pure-direct': 'a' * 64}, 'b' * 64))
            (staged / 'SOURCE_COMMIT.txt').write_text('main\n')
            self.assertRaises(SystemExit, G['staged_producer'], staged)
        result = self.run_stager('--step', '92')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step91 is required only for Step 3.6.92', result.stderr)
        result = self.run_stager('--step', '92', '--step90', 'x')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step90 is required only for Step 3.6.91', result.stderr)

    def test_step_91_is_userland_over_installed_step_90(self):
        # Step 3.6.91 (userland): the new Metal / NAM driver over the installed Step 3.6.90 of either pad, same KC
        # (KC map 91 -> 78) and startup jobs.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][91], 90)
        self.assertGreaterEqual(91, G['NO_VULKAN_STEP'])
        self.assertIn(91, G['UNIFIED_EXECUTABLES'])
        self.assertIn(91, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '91')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step90 is required only for Step 3.6.91', result.stderr)

    def test_step_90_is_package_over_installed_step_89(self):
        # Step 3.6.90 (package): the Step 90 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.89 of either pad (KC map 90 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][90], 89)
        self.assertGreaterEqual(90, G['NO_VULKAN_STEP'])
        self.assertIn(90, G['UNIFIED_EXECUTABLES'])
        self.assertIn(90, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '90')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step89 is required only for Step 3.6.90', result.stderr)

    def test_step_89_is_package_over_installed_step_88(self):
        # Step 3.6.89 (package): the Step 89 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.88 of either pad (KC map 89 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][89], 88)
        self.assertGreaterEqual(89, G['NO_VULKAN_STEP'])
        self.assertIn(89, G['UNIFIED_EXECUTABLES'])
        self.assertIn(89, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '89')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step88 is required only for Step 3.6.89', result.stderr)

    def test_step_88_is_package_over_installed_step_87(self):
        # Step 3.6.88 (package): the Step 88 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.87 of either pad (KC map 88 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][88], 87)
        self.assertGreaterEqual(88, G['NO_VULKAN_STEP'])
        self.assertIn(88, G['UNIFIED_EXECUTABLES'])
        self.assertIn(88, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '88')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step87 is required only for Step 3.6.88', result.stderr)

    def test_step_87_is_package_over_installed_step_86(self):
        # Step 3.6.87 (package): the Step 87 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.86 of either pad (KC map 87 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][87], 86)
        self.assertGreaterEqual(87, G['NO_VULKAN_STEP'])
        self.assertIn(87, G['UNIFIED_EXECUTABLES'])
        self.assertIn(87, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '87')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step86 is required only for Step 3.6.87', result.stderr)

    def test_step_86_is_package_over_installed_step_85(self):
        # Step 3.6.86 (package): the Step 86 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.85 of either pad (KC map 86 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][86], 85)
        self.assertGreaterEqual(86, G['NO_VULKAN_STEP'])
        self.assertIn(86, G['UNIFIED_EXECUTABLES'])
        self.assertIn(86, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '86')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step85 is required only for Step 3.6.86', result.stderr)

    def test_step_85_is_package_over_installed_step_84(self):
        # Step 3.6.85 (package): the Step 85 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.84 of either pad (KC map 85 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][85], 84)
        self.assertGreaterEqual(85, G['NO_VULKAN_STEP'])
        self.assertIn(85, G['UNIFIED_EXECUTABLES'])
        self.assertIn(85, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '85')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step84 is required only for Step 3.6.85', result.stderr)

    def test_step_84_is_package_over_installed_step_83(self):
        # Step 3.6.84 (package): the Step 84 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.83 of either pad (KC map 84 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][84], 83)
        self.assertGreaterEqual(84, G['NO_VULKAN_STEP'])
        self.assertIn(84, G['UNIFIED_EXECUTABLES'])
        self.assertIn(84, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '84')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step83 is required only for Step 3.6.84', result.stderr)

    def test_step_83_is_package_over_installed_step_82(self):
        # Step 3.6.83 (package): the Step 83 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.82 of either pad (KC map 83 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][83], 82)
        self.assertGreaterEqual(83, G['NO_VULKAN_STEP'])
        self.assertIn(83, G['UNIFIED_EXECUTABLES'])
        self.assertIn(83, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '83')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step82 is required only for Step 3.6.83', result.stderr)

    def test_step_82_is_package_over_installed_step_81(self):
        # Step 3.6.82 (package): the Step 82 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.81 of either pad (KC map 82 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][82], 81)
        self.assertGreaterEqual(82, G['NO_VULKAN_STEP'])
        self.assertIn(82, G['UNIFIED_EXECUTABLES'])
        self.assertIn(82, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '82')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step81 is required only for Step 3.6.82', result.stderr)

    def test_step_81_is_package_over_installed_step_80(self):
        # Step 3.6.81 (package): the Step 81 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.80 of either pad (KC map 81 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][81], 80)
        self.assertGreaterEqual(81, G['NO_VULKAN_STEP'])
        self.assertIn(81, G['UNIFIED_EXECUTABLES'])
        self.assertIn(81, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '81')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step80 is required only for Step 3.6.81', result.stderr)

    def test_step_80_is_package_over_installed_step_79(self):
        # Step 3.6.80 (package): the Step 80 KC, rebuilt Direct userland and the tip's userland units over the
        # installed Step 3.6.79 of either pad (KC map 80 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][80], 79)
        self.assertGreaterEqual(80, G['NO_VULKAN_STEP'])
        self.assertIn(80, G['UNIFIED_EXECUTABLES'])
        self.assertIn(80, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '80')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step79 is required only for Step 3.6.80', result.stderr)

    def test_step_79_is_userland_over_installed_step_78(self):
        # Step 3.6.79 (package): rebuilt Direct userland and the tip's userland units over the installed
        # Step 3.6.78 of either pad (KC map 79 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][79], 78)
        self.assertGreaterEqual(79, G['NO_VULKAN_STEP'])
        self.assertIn(79, G['UNIFIED_EXECUTABLES'])
        self.assertIn(79, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '79')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step78 is required only for Step 3.6.79', result.stderr)

    def test_step_78_is_userland_over_installed_step_77(self):
        # Step 3.6.78 (package): rebuilt Direct userland and the tip's userland units over pad1's
        # installed Step 3.6.77 (KC map 78 -> 78).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][78], 77)
        self.assertGreaterEqual(78, G['NO_VULKAN_STEP'])
        self.assertIn(78, G['UNIFIED_EXECUTABLES'])
        self.assertIn(78, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '78')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step77 is required only for Step 3.6.78', result.stderr)

    def test_step_77_is_userland_over_installed_step_76(self):
        # Step 3.6.77 (display batch 1x): rebuilt Direct userland and the tip's userland units over pad1's
        # installed Step 3.6.76 (KC map 77 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][77], 76)
        self.assertGreaterEqual(77, G['NO_VULKAN_STEP'])
        self.assertIn(77, G['UNIFIED_EXECUTABLES'])
        self.assertIn(77, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '77')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step76 is required only for Step 3.6.77', result.stderr)

    def test_step_76_is_userland_over_installed_step_75(self):
        # Step 3.6.76 (display batch 1w): rebuilt Direct userland over pad1's installed Step 3.6.75 (KC map 76 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][76], 75)
        self.assertGreaterEqual(76, G['NO_VULKAN_STEP'])
        self.assertIn(76, G['UNIFIED_EXECUTABLES'])
        self.assertIn(76, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '76')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step75 is required only for Step 3.6.76', result.stderr)

    def test_step_75_is_userland_over_installed_step_74(self):
        # Step 3.6.75 (display batch 1v): new Metal userland over pad1's installed Step 3.6.74 (KC map 75 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][75], 74)
        self.assertGreaterEqual(75, G['NO_VULKAN_STEP'])
        self.assertIn(75, G['UNIFIED_EXECUTABLES'])
        self.assertIn(75, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '75')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step74 is required only for Step 3.6.75', result.stderr)

    def test_step_74_is_userland_over_installed_step_73(self):
        # Step 3.6.74 (display batch 1u): new Metal userland over pad1's installed Step 3.6.73 (KC map 74 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][74], 73)
        self.assertGreaterEqual(74, G['NO_VULKAN_STEP'])
        self.assertIn(74, G['UNIFIED_EXECUTABLES'])
        self.assertIn(74, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '74')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step73 is required only for Step 3.6.74', result.stderr)

    def test_step_73_is_userland_over_installed_step_72(self):
        # Step 3.6.73 (display batch 1t): new Metal userland over pad1's installed Step 3.6.72 (KC map 73 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][73], 72)
        self.assertGreaterEqual(73, G['NO_VULKAN_STEP'])
        self.assertIn(73, G['UNIFIED_EXECUTABLES'])
        self.assertIn(73, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '73')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step72 is required only for Step 3.6.73', result.stderr)

    def test_step_72_is_userland_over_installed_step_71(self):
        # Step 3.6.72 (display batch 1s): new Metal userland over pad1's installed Step 3.6.71 (KC map 72 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][72], 71)
        self.assertGreaterEqual(72, G['NO_VULKAN_STEP'])
        self.assertIn(72, G['UNIFIED_EXECUTABLES'])
        self.assertIn(72, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '72')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step71 is required only for Step 3.6.72', result.stderr)

    def test_step_71_is_userland_over_installed_step_70(self):
        # Step 3.6.71 (display batch 1r): new Metal userland over pad1's installed Step 3.6.70 (KC map 71 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][71], 70)
        self.assertGreaterEqual(71, G['NO_VULKAN_STEP'])
        self.assertIn(71, G['UNIFIED_EXECUTABLES'])
        self.assertIn(71, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '71')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step70 is required only for Step 3.6.71', result.stderr)

    def test_step_70_is_userland_over_installed_step_69(self):
        # Step 3.6.70 (display batch 1q): new Metal userland over pad1's installed Step 3.6.69 (KC map 70 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][70], 69)
        self.assertGreaterEqual(70, G['NO_VULKAN_STEP'])
        self.assertIn(70, G['UNIFIED_EXECUTABLES'])
        self.assertIn(70, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '70')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step69 is required only for Step 3.6.70', result.stderr)

    def test_step_69_is_userland_over_installed_step_68(self):
        # Step 3.6.69 (display batch 1p): new Metal userland over pad1's installed Step 3.6.68 (KC map 69 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][69], 68)
        self.assertGreaterEqual(69, G['NO_VULKAN_STEP'])
        self.assertIn(69, G['UNIFIED_EXECUTABLES'])
        self.assertIn(69, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '69')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step68 is required only for Step 3.6.69', result.stderr)

    def test_step_68_is_userland_over_installed_step_67(self):
        # Step 3.6.68 (display batch 1o): new Metal userland over pad1's installed Step 3.6.67 (KC map 68 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][68], 67)
        self.assertGreaterEqual(68, G['NO_VULKAN_STEP'])
        self.assertIn(68, G['UNIFIED_EXECUTABLES'])
        self.assertIn(68, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '68')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step67 is required only for Step 3.6.68', result.stderr)

    def test_step_67_is_userland_over_installed_step_66(self):
        # Step 3.6.67 (display batch 1n): new Metal userland over pad1's installed Step 3.6.66 (KC map 67 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][67], 66)
        self.assertGreaterEqual(67, G['NO_VULKAN_STEP'])
        self.assertIn(67, G['UNIFIED_EXECUTABLES'])
        self.assertIn(67, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '67')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step66 is required only for Step 3.6.67', result.stderr)

    def test_step_66_is_userland_over_installed_step_65(self):
        # Step 3.6.66 (display batch 1m): new Metal userland over pad1's installed Step 3.6.65 (KC map 66 -> 65).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][66], 65)
        self.assertGreaterEqual(66, G['NO_VULKAN_STEP'])
        self.assertIn(66, G['UNIFIED_EXECUTABLES'])
        self.assertIn(66, G['DIRECT_DYLIBS'])
        result = self.run_stager('--step', '66')
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('--step65 is required only for Step 3.6.66', result.stderr)

    def test_step_52_is_the_userland_release_over_each_units_installed_line(self):
        # Step 3.6.52 ("S52"): S49's audited KC batch (KC map 52 -> 49) + userland over pad2's installed Step 3.6.50
        # (--step50) and pad1's installed Step 3.6.51 (--predecessor-step 51 --step51; no table value, pad2 skipped it).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][52], 50)
        self.assertEqual(G['DIRECT_SOURCE_52'] != '', True)
        for argv, message in ((('--step', '52'), '--step50 is required only for Step 3.6.51 and Step 3.6.52'),
                              (('--step', '52', '--predecessor-step', '51'), '--step51 is required only for Step 3.6.52'),
                              (('--step', '52', '--predecessor-step', '51', '--step50', 'x', '--step51', 'y'),
                               '--step50 is required only for Step 3.6.51'),
                              (('--step', '52', '--predecessor-step', '47', '--step50', 'x'),
                               '--predecessor-step names an installed step, from Step 3.6.29 on')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_51_is_the_userland_release_over_each_units_installed_line(self):
        # Step 3.6.51 ("S51"): S49's audited KC batch (KC map 51 -> 49) + userland over pad2's installed Step 3.6.50
        # (--step50) and pad1's installed Step 3.6.49 (--predecessor-step 49 --step49; no table value, pad2 skipped it).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][51], 50)
        self.assertEqual(G['DIRECT_SOURCE_51'] != '', True)
        for argv, message in ((('--step', '51'), '--step50 is required only for Step 3.6.51'),
                              (('--step', '50', '--step48', 'x', '--step50', 'y'), '--step50 is required only for Step 3.6.51'),
                              (('--step', '51', '--predecessor-step', '49'), '--step49 is required only for Step 3.6.51'),
                              (('--step', '51', '--predecessor-step', '47', '--step50', 'x'),
                               '--predecessor-step names an installed step, from Step 3.6.29 on')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_50_is_the_userland_release_over_step_48_with_the_step_49_kcs(self):
        # Step 3.6.50 ("S50"): S49's audited KC batch (KC map 50 -> 49) + userland over pad2's installed Step 3.6.48,
        # through --step48 (S49 never installed on pad2).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][50], 48)
        self.assertEqual(G['DIRECT_SOURCE_50'] != '', True)
        for argv, message in ((('--step', '50'), '--step48 is required only for Step 3.6.49 and Step 3.6.50'),
                              (('--step', '48', '--step46', 'x', '--step48', 'y'), '--step48 is required only for Step 3.6.49')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_49_is_the_kc_and_userland_release_over_step_48(self):
        # Step 3.6.49 ("S49"): its own audited KC batch (KC map 49 -> 49) + userland over pad2's installed Step 3.6.48,
        # through --step48.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][49], 48)
        self.assertEqual(G['DIRECT_SOURCE_49'] != '', True)
        for argv, message in ((('--step', '49'), '--step48 is required only for Step 3.6.49'),
                              (('--step', '48', '--step46', 'x', '--step48', 'y'), '--step48 is required only for Step 3.6.49')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_48_is_the_kc_and_userland_release_over_step_46(self):
        # Step 3.6.48 ("S48"): its own audited KC batch (KC map 48 -> 48) + userland over pad2's installed Step 3.6.46
        # (S47 never installed), through the existing --step46 with --predecessor-step 46.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][48], 46)
        self.assertEqual(G['DIRECT_SOURCE_48'] != '', True)

    def test_step_47_is_the_kc_and_userland_release_over_step_46(self):
        # Step 3.6.47 ("S47"): its own audited KC batch (KC map 47 -> 47) + userland over pad2's installed Step 3.6.46,
        # through --step46.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][47], 46)
        for argv, message in ((('--step', '47'), '--step46 is required only for Step 3.6.47'),
                              (('--step', '46', '--step45', 'x', '--step46', 'y'), '--step46 is required only for Step 3.6.47')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_46_is_the_userland_respin_over_step_45(self):
        # Step 3.6.46 ("S45.1"): the userland-only respin of Step 3.6.45 (same KC batch, KC map 46 -> 44) over pad2's installed
        # Step 3.6.45, through --step45 (pad1 takes it over its installed Step 3.6.44 with --predecessor-step 44).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][46], 45)
        for argv, message in ((('--step', '46'), '--step45 is required only for Step 3.6.46'),
                              (('--step', '45', '--step44', 'x', '--step45', 'y'), '--step45 is required only for Step 3.6.46')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_45_is_the_userland_respin_over_step_44(self):
        # Step 3.6.45: the userland-only respin of Step 3.6.44 (same KC batch, KC map 45 -> 44) over pad1's installed
        # Step 3.6.44, through --step44 (pad2 takes it over its installed Step 3.6.41 with --predecessor-step 41).
        self.assertEqual(G['INSTALLED_PREDECESSOR'][45], 44)
        for argv, message in ((('--step', '45'), '--step44 is required only for Step 3.6.45'),
                              (('--step', '44', '--step43', 'x', '--step44', 'y'), '--step44 is required only for Step 3.6.45')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_44_is_the_kc_release_over_step_43(self):
        # Step 3.6.44: the KC + userland release (debounced raw soft-ladder entry, FBF sync, WaitFence recovery) over pad1's
        # installed Step 3.6.43, through --step43.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][44], 43)
        for argv, message in ((('--step', '44'), '--step43 is required only for Step 3.6.44'),
                              (('--step', '43', '--step42', 'x', '--step43', 'y'), '--step43 is required only for Step 3.6.44')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_43_is_the_batched_kc_release_over_step_42(self):
        # Step 3.6.43: the batched KC + userland release (fence recovery, iconservices targetarch, CPU batch2) over pad1's
        # installed Step 3.6.42, through --step42.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][43], 42)
        self.assertGreaterEqual(43, G['NO_VULKAN_STEP'])
        for argv, message in ((('--step', '43'), '--step42 is required only for Step 3.6.43'),
                              (('--step', '42', '--step41', 'x', '--step42', 'y'), '--step42 is required only for Step 3.6.43')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_42_is_the_reroll_over_step_41(self):
        # Step 3.6.42: the claude/next producer with the WindowServer shared-event and RenderBox FBF fixes over the installed
        # Step 3.6.41 (both units), through --step41.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][42], 41)
        self.assertGreaterEqual(42, G['NO_VULKAN_STEP'])
        self.assertNotEqual(G['UNIFIED_EXECUTABLES'][42], G['UNIFIED_EXECUTABLES'][41])
        self.assertNotEqual(G['DIRECT_DYLIBS'][42], G['DIRECT_DYLIBS'][41])
        for argv, message in ((('--step', '42'), '--step41 is required only for Step 3.6.42'),
                              (('--step', '42', '--step40', 'x', '--step41', 'y'), '--step40 is required only for Step 3.6.41'),
                              (('--step', '41', '--step40', 'x', '--step41', 'y'), '--step41 is required only for Step 3.6.42')):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_26_producers_are_pinned_to_the_merge_207_producer(self):
        # BUILD-s36p26-metal-m207.md: the unified Merge #207 producer built at Merge #208.
        self.assertEqual(G['UNIFIED_EXECUTABLES'][26], {
            'hybrid': '9d8f21c97dc426a5e147c7dac5662b28715579b2d0f00c08d9a43c9cb7383eb5',
            'pure-direct': 'a674c3153fb2f5ffd35813efc47199c9e51c0a1b8a3953a423fd2d9bce87ddee'})
        self.assertEqual(G['DIRECT_DYLIBS'][26], '7a8dcbf30ade8711655badd621a4eca2067e94eb62cb1c5a37c5f12ff2910ddf')
        self.assertEqual(G['DIRECT_SOURCE_26'], '556ad9a3e91b1f0a95ee72b9e20c8af812057c03')
        merged = subprocess.run(['git', '-C', str(REPO), 'merge-base', '--is-ancestor',
                                 pick_rev(G['DIRECT_SOURCE_26'], '2fc9192529499d220d5f9def5f4ff65ed0e8a976'), 'HEAD'], env=GIT_ENV)
        self.assertEqual(merged.returncode, 0)
        self.assertIn("26: DIRECT_SOURCE_26, 27: DIRECT_SOURCE_27,\n                            28: DIRECT_SOURCE_28, 29: DIRECT_SOURCE_29,\n"
                      "                            30: DIRECT_SOURCE_30, 31: DIRECT_SOURCE_31,\n"
                      "                            32: DIRECT_SOURCE_32, 33: DIRECT_SOURCE_33, 34: DIRECT_SOURCE_34, 35: DIRECT_SOURCE_35,\n"
                      "                            36: DIRECT_SOURCE_36, 37: DIRECT_SOURCE_37, 38: DIRECT_SOURCE_38,\n"
                      "                            39: DIRECT_SOURCE_39, 40: DIRECT_SOURCE_40, 41: DIRECT_SOURCE_41, 42: DIRECT_SOURCE_42, 43: DIRECT_SOURCE_43, 44: DIRECT_SOURCE_44, 45: DIRECT_SOURCE_45, 46: DIRECT_SOURCE_46, 47: DIRECT_SOURCE_47, 48: DIRECT_SOURCE_48, 49: DIRECT_SOURCE_49, 50: DIRECT_SOURCE_50, 51: DIRECT_SOURCE_51, 52: DIRECT_SOURCE_52, 53: DIRECT_SOURCE_53, 54: DIRECT_SOURCE_54, 55: DIRECT_SOURCE_55, 56: DIRECT_SOURCE_56, 57: DIRECT_SOURCE_57, 58: DIRECT_SOURCE_58, 59: DIRECT_SOURCE_59, 60: DIRECT_SOURCE_60, 61: DIRECT_SOURCE_61, 62: DIRECT_SOURCE_62, 63: DIRECT_SOURCE_63, 64: DIRECT_SOURCE_64, 65: DIRECT_SOURCE_65, 66: DIRECT_SOURCE_66, 67: DIRECT_SOURCE_67, 68: DIRECT_SOURCE_68, 69: DIRECT_SOURCE_69, 70: DIRECT_SOURCE_70, 71: DIRECT_SOURCE_71, 72: DIRECT_SOURCE_72, 73: DIRECT_SOURCE_73, 74: DIRECT_SOURCE_74, 75: DIRECT_SOURCE_75, 76: DIRECT_SOURCE_76, 77: DIRECT_SOURCE_77, 78: DIRECT_SOURCE_78, 79: DIRECT_SOURCE_79, 80: DIRECT_SOURCE_80, 81: DIRECT_SOURCE_81, 82: DIRECT_SOURCE_82, 83: DIRECT_SOURCE_83, 84: DIRECT_SOURCE_84, 85: DIRECT_SOURCE_85, 86: DIRECT_SOURCE_86, 87: DIRECT_SOURCE_87, 88: DIRECT_SOURCE_88, 89: DIRECT_SOURCE_89, 90: DIRECT_SOURCE_90, 91: DIRECT_SOURCE_91, 92: DIRECT_SOURCE_92}[args.step]",
                      STAGER.read_text())
        # Step 3.6.32 (pad2) carries the Step 3.6.31 producer unchanged.
        self.assertEqual((G['UNIFIED_EXECUTABLES'][32], G['DIRECT_DYLIBS'][32], G['DIRECT_SOURCE_32']),
                         (G['UNIFIED_EXECUTABLES'][31], G['DIRECT_DYLIBS'][31], G['DIRECT_SOURCE_31']))
        # Step 3.6.27 (pad1) carries the Step 3.6.26 producer unchanged.
        self.assertEqual((G['UNIFIED_EXECUTABLES'][27], G['DIRECT_DYLIBS'][27], G['DIRECT_SOURCE_27']),
                         (G['UNIFIED_EXECUTABLES'][26], G['DIRECT_DYLIBS'][26], G['DIRECT_SOURCE_26']))

    def test_step_26_takes_the_installed_step_3_6_25_and_the_fastrpc_stage(self):
        # Both units run Step 3.6.25 + Path B: Step 3.6.26 reads the installed trust from the Step 3.6.25 kit
        # (--step25) and installs the _modver=1.0 FastRPC userland (--fastrpc-stage), which no earlier step takes.
        self.assertEqual(G['INSTALLED_PREDECESSOR'][26], 25)
        self.assertEqual(G['FASTRPC_STEP'], 26)
        for argv, message in (
            (('--step', '26', '--fastrpc-stage', 'f'), '--step25 is required only for Step 3.6.26'),
            (('--step', '26', '--step23', 'x', '--fastrpc-stage', 'f'),
             '--step23 is required only for Step 3.6.24 and Step 3.6.25'),
            (('--step', '25', '--step23', 'x', '--step25', 'y'), '--step25 is required only for Step 3.6.26'),
            (('--step', '26', '--step25', 'x'), '--fastrpc-stage is required only from Step 3.6.26 on'),
            (('--step', '25', '--step23', 'x', '--fastrpc-stage', 'f'),
             '--fastrpc-stage is required only from Step 3.6.26 on'),
            (('--step', '24', '--step23', 'x', '--fastrpc-stage', 'f'),
             '--fastrpc-stage is required only from Step 3.6.26 on'),
        ):
            with self.subTest(argv=argv):
                result = self.run_stager(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, '-B', str(STAGER), '--step', '26', '--step25', 'x',
                                     '--fastrpc-stage', 'f', 'p', 'b', 'c', 'o'], cwd=directory,
                                    capture_output=True, text=True)
            self.assertTrue((Path(directory) / 'o/ul-s36p26/live').is_dir())
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn('is required only', result.stderr)
        self.assertIn('FileNotFoundError', result.stderr)

    def test_the_stager_owns_the_fastrpc_unit(self):
        # The freshness gate never asks for a disposition of a unit the stager writes itself; vtenc-probe, whose
        # carried row only has its bytes swapped, stays under it.
        self.assertIn(G['FASTRPC_UNIT'], G['STAGER_UNITS'])
        self.assertIn(G['FASTRPC_UNIT'], G['STAGER_OWNED'])
        self.assertNotIn('vtenc-probe', G['STAGER_OWNED'])
        self.assertEqual(set(G['STAGER_UNITS']) - set(G['STAGER_OWNED']), {'vtenc-probe', 'piano-ane-helper'})
        self.assertIn('carried_units = set(by_unit) - set(STAGER_OWNED)', STAGER.read_text())
        self.assertEqual(G['FASTRPC_DEST'], '/usr/local/libexec/piano-fastrpc')

    def test_one_disposition_per_unit(self):
        for argv in (('--rebuild-unit', 'u', '--accept-stale', 'u=r'), ('--rebuild-unit', 'u', '--rebuild-unit', 'u'),
                     ('--replace-bundle', 'u=d', '--rebuild-unit', 'u')):
            with self.subTest(argv=argv):
                result = self.run_stager('--step', '23', '--step22', 'x', *argv)
                self.assertEqual(result.returncode, 2)
                self.assertIn('rebuilt, replaced or accepted once', result.stderr)

SKEL = b'\x7fELF\x01\x01\x01' + bytes(9) + b'hexagon calculator skel fixture'


def fastrpc_stage(directory, arm64e=True, listed=True):
    """A FastRPC stage like fastrpc-m197-tools: two signed arm64 Mach-Os, the Hexagon skel, optional arm64e builds."""
    stage_dir = Path(directory) / 'fastrpc'
    (stage_dir / 'arm64e').mkdir(parents=True)
    for name, arch, inside in (('hello', 'arm64', 'piano-fastrpc-hello'), ('cdsprpc', 'arm64', 'libcdsprpc.dylib'),
                               ('hello-e', 'arm64e', 'arm64e/piano-fastrpc-hello'),
                               ('cdsprpc-e', 'arm64e', 'arm64e/libcdsprpc.dylib')):
        if inside.startswith('arm64e/') and not arm64e:
            continue
        built = compile_macho(directory, name, arch)
        subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', built], check=True,
                       capture_output=True)
        built.rename(stage_dir / inside)
    (stage_dir / 'libcalculator_skel.so').write_bytes(SKEL)
    (stage_dir / 'MANIFEST.txt').write_text('fixture\n')
    names = sorted(p.relative_to(stage_dir).as_posix() for p in stage_dir.rglob('*') if p.is_file())
    if not listed:
        names = [name for name in names if not name.startswith('arm64e/')]
    (stage_dir / 'SHA256SUMS').write_text(''.join(f'{G["digest"](stage_dir / n)}  {n}\n' for n in names))
    return stage_dir


def recognizeme_addon(directory):
    """A synthetic local RecognizeMe-piano build: the two signed bundles and the Aqua agent plist."""
    addon = Path(directory) / 'RecognizeMe-addon'
    for bundle_name, executable in (('RecognizeMe.app', 'RecognizeMe'), ('RecognizeMe.prefPane', 'RecognizeMe')):
        bundle = addon / bundle_name
        (bundle / 'Contents/MacOS').mkdir(parents=True)
        (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps({
            'CFBundleExecutable': executable, 'CFBundleIdentifier': f'org.example.{bundle_name}', 'CFBundlePackageType': 'BNDL'}))
        built = compile_macho(directory, bundle_name.replace('.', '-'), 'arm64e')
        built.rename(bundle / 'Contents/MacOS' / executable)
        subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', bundle], check=True, capture_output=True)
    (addon / 'ryo.RecognizeMe.agent.plist').write_bytes(plistlib.dumps({
        'Label': 'ryo.RecognizeMe.agent', 'ProgramArguments': [G['stage'].RECOGNIZEME_CLIENT, '--background'],
        'LimitLoadToSessionType': 'Aqua'}))
    return addon


class RecognizemeAddon(unittest.TestCase):
    """--recognizeme-dir stages stage.py's unit recognizeme (files, job, untrusted consent client) into the kit."""

    def test_unit_rows_stages_the_addon_unit(self):
        with tempfile.TemporaryDirectory() as directory:
            addon = recognizeme_addon(directory)
            rows = G['unit_rows'](G['stage'].RECOGNIZEME_UNIT, Path(directory) / 'build', '--recognizeme-dir',
                                  check=True, recognizeme=addon)
            by_dest = {f['dest']: f for f, _ in rows}
            stage = G['stage']
            self.assertIn('/Library/PreferencePanes/RecognizeMe.prefPane/Contents/MacOS/RecognizeMe', by_dest)
            self.assertIn('/Applications/RecognizeMe.app/Contents/Info.plist', by_dest)
            self.assertEqual(by_dest[stage.RECOGNIZEME_JOB]['kind'], 'agent')
            self.assertEqual(by_dest[stage.RECOGNIZEME_JOB]['label'], 'ryo.RecognizeMe.agent')
            client = (addon / 'RecognizeMe.app/Contents/MacOS/RecognizeMe').read_bytes()
            self.assertEqual(by_dest[stage.RECOGNIZEME_CLIENT]['untrusted_cdhashes'],
                             {'thin': stage.macho_cdhash(client)})


class FastRpcStage(unittest.TestCase):
    """--fastrpc-stage: the _modver=1.0 FastRPC userland is verified, installed under FASTRPC_DEST and identified."""

    def test_rows_and_identities(self):
        with tempfile.TemporaryDirectory() as directory:
            stage_dir = fastrpc_stage(directory)
            rows, record = G['fastrpc_rows'](stage_dir)
        dest = G['FASTRPC_DEST']
        by_dest = {row['dest']: row for row, _ in rows}
        self.assertEqual(sorted(by_dest), sorted(f'{dest}/{name}' for name in (
            'piano-fastrpc-hello', 'libcdsprpc.dylib', 'libcalculator_skel.so',
            'arm64e/piano-fastrpc-hello', 'arm64e/libcdsprpc.dylib')))
        self.assertTrue(all(row['unit'] == 'piano-fastrpc-tools' and row['owner'] == 'root:wheel'
                            for row in by_dest.values()))
        self.assertEqual(by_dest[f'{dest}/libcalculator_skel.so']['mode'], '0644')
        self.assertEqual(by_dest[f'{dest}/arm64e/piano-fastrpc-hello']['mode'], '0755')
        self.assertEqual(by_dest[f'{dest}/arm64e/piano-fastrpc-hello']['staged'],
                         'files/piano-fastrpc-tools/arm64e/piano-fastrpc-hello')
        self.assertEqual(record['piano-fastrpc-hello']['architectures'], ['arm64'])
        self.assertEqual(record['arm64e/libcdsprpc.dylib']['architectures'], ['arm64e'])
        self.assertEqual(record['libcalculator_skel.so'], {'bytes': len(SKEL), 'sha256': G['stage'].sha(SKEL)})
        machos = [name for name in record if 'cdhash' in record[name]]
        self.assertEqual(len(machos), 4)
        for row, data in rows:
            # Each Mach-O row's CDHash is the one its identity reads: the overlay the trust cache must take.
            name = row['dest'][len(dest) + 1:]
            self.assertEqual(G['hashes'](name, data), {record[name]['cdhash']} if name in machos else set())

    def test_the_arm64e_builds_are_optional(self):
        with tempfile.TemporaryDirectory() as directory:
            rows, record = G['fastrpc_rows'](fastrpc_stage(directory, arm64e=False))
        self.assertEqual(sorted(record), ['libcalculator_skel.so', 'libcdsprpc.dylib', 'piano-fastrpc-hello'])
        self.assertEqual(len(rows), 3)

    def test_refusals(self):
        with tempfile.TemporaryDirectory() as directory:
            stage_dir = fastrpc_stage(directory)
            (stage_dir / 'libcalculator_skel.so').write_bytes(SKEL + b'x')
            with self.assertRaises(subprocess.CalledProcessError):
                G['fastrpc_rows'](stage_dir)
        with tempfile.TemporaryDirectory() as directory:
            stage_dir = fastrpc_stage(directory)
            (stage_dir / 'SHA256SUMS').unlink()
            with self.assertRaisesRegex(SystemExit, 'no SHA256SUMS'):
                G['fastrpc_rows'](stage_dir)
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaisesRegex(SystemExit, 'not in its SHA256SUMS: arm64e/'):
                G['fastrpc_rows'](fastrpc_stage(directory, listed=False))
        with tempfile.TemporaryDirectory() as directory:
            stage_dir = fastrpc_stage(directory)
            (stage_dir / 'libcalculator_skel.so').unlink()
            with self.assertRaises((SystemExit, subprocess.CalledProcessError)):
                G['fastrpc_rows'](stage_dir)
        with tempfile.TemporaryDirectory() as directory:
            stage_dir = fastrpc_stage(directory, arm64e=False)
            (stage_dir / 'piano-fastrpc-hello').write_bytes(b'#!/bin/sh\n')
            names = ('libcalculator_skel.so', 'libcdsprpc.dylib', 'piano-fastrpc-hello', 'MANIFEST.txt')
            (stage_dir / 'SHA256SUMS').write_text(''.join(f'{G["digest"](stage_dir / n)}  {n}\n' for n in names))
            with self.assertRaisesRegex(SystemExit, 'signed Mach-Os'):
                G['fastrpc_rows'](stage_dir)


# The host's real release inputs, named by the environment (the test is skipped without them):
# PIANO_RELEASE_STAGING (the Step 3.6.26 staging directory: step36p25-predecessor/, fastrpc-m197-tools/,
# direct-metal-m207-unified/), PIANO_RELEASE_STEP15_KIT (the sealed out/step36p15) and PIANO_RELEASE_MICNS (the
# signed Merge #141 PianoMicNS.driver with its build.json).
STAGING = Path(os.environ.get('PIANO_RELEASE_STAGING', '/nonexistent'))
STEP15_KIT = Path(os.environ.get('PIANO_RELEASE_STEP15_KIT', '/nonexistent'))
MICNS = Path(os.environ.get('PIANO_RELEASE_MICNS', '/nonexistent'))
REAL = (STAGING / 'step36p25-predecessor/SHA256SUMS', STAGING / 'fastrpc-m197-tools/SHA256SUMS',
        STAGING / 'direct-metal-m207-unified/SHA256SUMS', STEP15_KIT / 'manifest.json', MICNS)


@unittest.skipUnless(all(path.exists() for path in REAL),
                     'PIANO_RELEASE_STAGING, PIANO_RELEASE_STEP15_KIT and PIANO_RELEASE_MICNS name the real inputs')
class RealStep26(unittest.TestCase):
    """The stager on the real Step 3.6.26 inputs: the Step 3.6.25 predecessor kit, the Merge #207 producer and the
    FastRPC m197 tools. Host only; the output is a temporary directory."""

    def test_stage(self):
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory) / 'out'
            result = subprocess.run([
                sys.executable, '-B', str(STAGER), '--step', '26', '--step25', STAGING / 'step36p25-predecessor',
                '--fastrpc-stage', STAGING / 'fastrpc-m197-tools', '--rebuild-unit', 'piano-top',
                '--replace-bundle', f'audio-pianomicns={MICNS}',
                '--accept-stale', 'piano-rotated=host test: build-piano-rotated.sh compiles none of SensorsRpc.c',
                STEP15_KIT, STAGING / 'direct-metal-m207-unified',
                STAGING / 'direct-metal-m207-unified/piano-direct-metal',
                out], capture_output=True, text=True, env={**GIT_ENV, 'PIANO_TEST_NO_REAL_DEVICE': '1'})
            self.assertEqual(result.returncode, 0, result.stdout[-3000:] + result.stderr[-3000:])
            live = json.loads((out / 'ul-s36p26/live/live.json').read_text())
        self.assertEqual(live['installed_trust'], 'Step 3.6.25')
        self.assertEqual(live['installed_trust_sha256'],
                         'a2aeebc39780f930e78d3521e13af4c5e34a56b92423125f377477d8c5e428d4')
        self.assertEqual(live['untrusted_as_installed'], 0)
        self.assertEqual(live['metal']['merge'], G['DIRECT_SOURCE_26'])
        tools = live['fastrpc_m197_tools']
        self.assertEqual(tools['destination'], '/usr/local/libexec/piano-fastrpc')
        self.assertEqual({name: entry['sha256'] for name, entry in tools['files'].items()}, {
            'piano-fastrpc-hello': '3997217ddb8f75a99bf9f31a709ebb29b044cb46ce0320bbda4a28bddfff11fb',
            'libcdsprpc.dylib': '88a4d99a14565da09c7d836372c302452a485beaacc2ad9dae715a3cd516b600',
            'libcalculator_skel.so': '565de974e21504468c79b4c89148896b1fc74364708e74c06e62623503ac731d',
            'arm64e/piano-fastrpc-hello': 'f2ada98be9684998885717e5e04eb223958840059371f16e0a80848c9fbd91ce',
            'arm64e/libcdsprpc.dylib': '73abbe2073c15bef02a4be58a639e25984420008315bd06e2cd50a8a0c640226'})
        # arm64 libcdsprpc's CDHash is already in the installed Step 3.6.25 trust; the other three are added.
        added = set(live['trust']['added_cdhashes'])
        self.assertLessEqual({'ab92d3f1b6ce446e6af7d701298b4e09575e51b2', '6eb999c3f28a2f33045b93741ecd05ae0b96377d',
                              '67b1c801b6c823f1a09042af21b65587a1a1de0a'}, added)
        self.assertNotIn('9a881a7745803c63f5765b47f6af55818ab9e3e9', added)
        self.assertEqual(live['trust']['predecessor_count'], 19023)
        rows = [row for row in live['files'] if row['dest'].startswith('/usr/local/libexec/piano-fastrpc/')]
        self.assertEqual(len(rows), 5)


if __name__ == '__main__':
    unittest.main()
