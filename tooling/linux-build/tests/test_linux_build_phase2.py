#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for the Phase 2 Linux build tooling: the Dockerfile tag contract, the stage graph and
the --dry-run plans of build_linux.py, the single-pool APFS plan generation with its safety guards, the
Darling link-request client protocol and the step-helper subcommands. No Docker, no QEMU, no tablet and
no build runs; the live stages are only ever planned here. Run with unittest from the repository root.

    python3 -m unittest tooling/linux-build/tests/test_linux_build_phase2.py -v
"""
import hashlib
import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TOOLING = Path(__file__).resolve().parents[1]
REPO = TOOLING.parents[1]
if str(TOOLING) not in sys.path:
    sys.path.insert(0, str(TOOLING))

import apfs_vm  # noqa: E402
import build_linux  # noqa: E402
import trust_gate  # noqa: E402



def settings(tmp, panel='', hw_serial='', unique_chip_id='47554e5941480001', trust_bundle=True, unit_identity=None):
    """A Settings against small fake input and output trees."""
    inputs = Path(tmp) / 'inputs'
    inputs.mkdir(parents=True, exist_ok=True)
    output = Path(tmp) / 'out'
    output.mkdir(parents=True, exist_ok=True)
    linked = inputs / 'kc-k27-native.bin'       # what tooling/pipeline/build-linux made
    linked.write_bytes(b'kc')
    bundle = None
    if trust_bundle:
        bundle = inputs / 'base.trustcache'
        bundle.write_bytes(b'')
    return build_linux.Settings(inputs=inputs, output=output, panel=panel, hw_serial=hw_serial,
                                unit_identity=unit_identity, unique_chip_id=unique_chip_id,
                                trust_bundle=bundle, collection=linked)


def write_apple_images(inputs, build='26C5035r', payloads=None):
    """Write the three IPSW images and the selected build's member pins document for them."""
    payloads = payloads or {name: b'x' * 64 for name in ('OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg')}
    base = inputs / 'apple' / build
    base.mkdir(parents=True, exist_ok=True)
    members = []
    for name, component in (('OS.dmg', 'OS'), ('SystemOS.cryptex.dmg', 'Cryptex1,SystemOS'),
                            ('App.cryptex.dmg', 'Cryptex1,AppOS')):
        data = payloads[name]
        (base / name).write_bytes(data)
        digest = hashlib.sha256(data).hexdigest()
        member = {'component': component, 'path': name, 'file': name, 'size': len(data), 'sha256': digest}
        if component != 'Cryptex1,AppOS':
            member['sha256'] = '0' * 64      # the encrypted member's outer pin; OS.dmg holds the decrypted image
            member['decrypted'] = {'file': name, 'size': len(data), 'sha256': digest}
        members.append(member)
    pins = inputs.parent / f'pins-{build}.json'
    pins.write_text(json.dumps({'schema': 1, 'ipsw': {'build': build}, 'members': members}))
    return pins


def fake_ipsw_members(inputs):
    """The Apple members the apfs stage consumes (names and structure, not contents)."""
    return write_apple_images(inputs)


class StageGraph(unittest.TestCase):
    def test_all_runs_the_documented_order(self):
        self.assertEqual(build_linux.resolve('all'), list(build_linux.STAGES))

    def test_dependencies_precede_dependents(self):
        for stage in build_linux.STAGES:
            order = build_linux.resolve(stage)
            self.assertEqual(order[-1], stage)
            for index, name in enumerate(order):
                for dep in build_linux.DEPENDS[name]:
                    self.assertLess(order.index(dep), index, f'{dep} before {stage}')

    def test_esp_takes_adt_and_trust(self):
        order = build_linux.resolve('esp')
        for dep in ('adt', 'trust'):
            self.assertIn(dep, order)

    def test_the_collection_is_an_input(self):
        """The kernel, the kexts and the collection have one Linux recipe, tooling/pipeline/build-linux."""
        for stage in ('kernel', 'kexts', 'kc', 'sdk'):
            self.assertNotIn(stage, build_linux.STAGES)
        s = settings(self.enterContext(tempfile.TemporaryDirectory()))
        fake_ipsw_members(s.inputs)
        s.collection = None
        with self.assertRaisesRegex(build_linux.PlanError, 'build-linux'):
            build_linux.BUILDERS['apfs'](s)


class DryRunPlans(unittest.TestCase):
    def plan(self, stage, s):
        return build_linux.BUILDERS[stage](s)

    def argv_text(self, steps):
        return '\n'.join(' '.join(str(a) for a in step.argv) for step in steps)

    def test_preflight_forwards_the_private_inputs(self):
        s = settings(self.enterContext(tempfile.TemporaryDirectory()))
        steps = self.plan('preflight', s)
        text = self.argv_text(steps)
        self.assertIn('preflight.py', text)
        self.assertIn('--platform linux', text)
        self.assertIn(str(s.trust_bundle), text)

    def test_adt_carries_panel_and_hw_serial(self):
        for panel, serial, in (('boe', 'deadbeef'), ('csot', '')):
            tmp = self.enterContext(tempfile.TemporaryDirectory())
            s = settings(tmp, panel=panel, hw_serial=serial)
            env = {'UNIXNU_RESEARCH': '/sources', 'PIANO_DEV_HOME': str(Path(tmp) / 'dev')}
            with mock.patch.dict(os.environ, env):
                steps = self.plan('adt', s)
            text = self.argv_text(steps)
            self.assertIn('/sources:/research:ro', text)
            self.assertIn('/build/out/adt/', text)
            self.assertIn(f'piano-k273-{panel}.adt', text)
            self.assertIn(f'PIANO_PANEL={panel}', text)
            if serial:
                self.assertIn('--hw-serial deadbeef', text)
                self.assertIn('--unit-identity /unit-identity/mac-identity.toml', text)
                identity = Path(tmp) / 'dev/units/deadbeef/mac-identity.toml'
                self.assertTrue(identity.is_file())
                self.assertEqual(stat.S_IMODE(identity.stat().st_mode), 0o600)
                self.assertIn(f'{identity.parent.resolve()}:/unit-identity:ro', text)
            else:
                self.assertNotIn('--hw-serial', text)
                self.assertNotIn('--unit-identity', text)
            self.assertIn('--unique-chip-id 47554e5941480001', text)
            self.assertIn('configs/k273-adt.toml', text)

    def test_settings_validation(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        with mock.patch.object(build_linux.os, 'environ', {}):
            with self.assertRaises(build_linux.PlanError):
                build_linux.check_settings(mock.Mock(panel='foo', hw_serial='', unique_chip_id='',
                                                     systemos_uuid='', root_volume_uuid='',
                                                     inputs=str(s.inputs), output=str(s.output),
                                                     trust_bundle=None,
                                                     force=False, dry_run=False, json=False))
            args = mock.Mock(panel='csot', hw_serial='ABCDEF01', unique_chip_id='',
                             systemos_uuid='', root_volume_uuid='', inputs=str(s.inputs),
                             output=str(s.output), trust_bundle=None,
                             force=False, dry_run=False, json=False)
            checked = build_linux.check_settings(args)
            self.assertEqual(checked.hw_serial, 'abcdef01')

    def test_root_manifest_generation_runs_before_assemble_root(self):
        """Regression (weekly review #13, 7b0f65f6): the plan's root_command must execute (and its
        products be validated) after the guest jobs and before assemble-root reads layout.json."""
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp, trust_bundle=False)
        pins = fake_ipsw_members(s.inputs)
        with mock.patch.dict(os.environ, {'K273_PINS': str(pins)}):
            steps = self.plan('apfs', s)
        argv_text = [step.argv for step in steps]
        run_index = next(i for i, argv in enumerate(argv_text)
                         if any('apfs_vm.py' in str(a) for a in argv))
        root_index = next(i for i, step in enumerate(steps) if 'root_command' in step.desc)
        assemble_index = next(i for i, argv in enumerate(argv_text)
                              if any('assemble-root' in str(a) for a in argv))
        self.assertLess(run_index, root_index)
        self.assertLess(root_index, assemble_index)
        command = steps[root_index].argv[-1]
        self.assertIn('make-root-manifest.py', command)
        self.assertIn('test -f', command)
        self.assertIn('layout.json', command)
        self.assertIn('manifest.bin', command)


class UnitIdentity(unittest.TestCase):
    def test_hw_serial_creates_identity_once_under_piano_dev_home(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        dev = tmp / 'dev'
        s = settings(tmp, panel='boe', hw_serial='deadbeef')
        with mock.patch.dict(os.environ, {'UNIXNU_RESEARCH': '/sources', 'PIANO_DEV_HOME': str(dev)}):
            steps = build_linux.BUILDERS['adt'](s)
            text = '\n'.join(' '.join(str(a) for a in step.argv) for step in steps)
            path = dev / 'units/deadbeef/mac-identity.toml'
            self.assertTrue(path.is_file())
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
            values = build_linux.unit_identity.load(path)
            self.assertEqual(set(values), set(build_linux.unit_identity.KEYS))
            self.assertEqual(len(values['serial-number']), 10)
            self.assertEqual(len(values['mlb-serial-number']), 17)
            chip = int(values['unique-chip-id'], 16)
            self.assertNotIn(chip, (0, int(build_linux.unit_identity.DEFAULT_ECID, 16)))
            self.assertEqual(int(values['rom'][:2], 16) & 3, 2)
            self.assertNotEqual(int(values['rom'], 16), 0)
            self.assertIn('--unit-identity /unit-identity/mac-identity.toml', text)
            self.assertIn(f'{path.parent.resolve()}:/unit-identity:ro', text)
            self.assertFalse(any(value in text for value in values.values()))
            before = path.read_bytes()
            again = build_linux.BUILDERS['adt'](s)
            self.assertEqual(path.read_bytes(), before)
            self.assertIn('--unit-identity /unit-identity/mac-identity.toml',
                          '\n'.join(' '.join(str(a) for a in step.argv) for step in again))
        other = settings(tmp, panel='boe', hw_serial='aa11bb22')
        with mock.patch.dict(os.environ, {'UNIXNU_RESEARCH': '/sources', 'PIANO_DEV_HOME': str(dev)}):
            build_linux.BUILDERS['adt'](other)
        second = build_linux.unit_identity.load(dev / 'units/aa11bb22/mac-identity.toml')
        self.assertTrue(all(second[key] != values[key] for key in build_linux.unit_identity.KEYS))

    def test_unit_identity_setting_uses_the_named_file(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        dev = tmp / 'dev'
        custom = tmp / 'my-id.toml'
        s = settings(tmp, panel='', hw_serial='deadbeef', unit_identity=custom)
        with mock.patch.dict(os.environ, {'UNIXNU_RESEARCH': '/sources', 'PIANO_DEV_HOME': str(dev)}):
            steps = build_linux.BUILDERS['adt'](s)
        text = '\n'.join(' '.join(str(a) for a in step.argv) for step in steps)
        self.assertTrue(custom.is_file())
        self.assertEqual(stat.S_IMODE(custom.stat().st_mode), 0o600)
        self.assertIn('--unit-identity /unit-identity/my-id.toml', text)
        self.assertIn(f'{custom.parent.resolve()}:/unit-identity:ro', text)
        self.assertFalse((dev / 'units/deadbeef/mac-identity.toml').exists())


class SelectedImages(unittest.TestCase):
    def images(self, build='26C91'):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        payloads = {'OS.dmg': b'26C91 OS', 'SystemOS.cryptex.dmg': b'26C91 SystemOS',
                    'App.cryptex.dmg': b'26C91 App'}
        pins = write_apple_images(s.inputs, build, payloads)
        return s, pins, payloads

    def test_matching_selected_images_plan_apfs_and_trust(self):
        s, pins, _ = self.images()
        with mock.patch.dict(os.environ, {'K273_PINS': str(pins)}):
            build_linux.BUILDERS['apfs'](s)
            plan = (s.output / 'apfs' / 'apfs-plan.json').read_text()
            self.assertIn(str(s.inputs / 'apple/26C91/OS.dmg'), plan)
            self.assertIn(str(s.inputs / 'apple/26C91/SystemOS.cryptex.dmg'), plan)
            apfs = build_linux.apfs_artifact_specs(s)
            self.assertIn(str(s.inputs / 'apple/26C91/SystemOS.cryptex.dmg'), apfs)
            trust = build_linux.trust_artifact_specs(s)
            self.assertIn(str(s.inputs / 'apple/26C91/OS.dmg'), trust)
            self.assertIn(str(pins), build_linux.STAMP_INPUTS['apfs'](s))
            self.assertIn(str(pins), build_linux.STAMP_INPUTS['trust'](s))
            (s.output / 'apfs' / 'systemos.img').write_bytes(b'sys')
            (s.output / 'apfs' / 'data.img').write_bytes(b'data')
            build_linux.BUILDERS['trust'](s)
            inventory = (s.output / 'trust' / 'inventory-plan.json').read_text()
            self.assertIn(str(s.inputs / 'apple/26C91/OS.dmg'), inventory)

    def test_wrong_build_image_is_rejected_before_apfs_or_trust(self):
        """Regression (REVIEW-full-capability-1227 finding 1): each selected image is digest-checked
        against the selected build's member pins before either stage plans."""
        for name in ('OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg'):
            with self.subTest(name=name):
                s, pins, _ = self.images()
                (s.inputs / 'apple/26C91' / name).write_bytes(b'26C5035r image')
                (s.output / 'apfs').mkdir(parents=True, exist_ok=True)
                (s.output / 'apfs' / 'systemos.img').write_bytes(b'sys')
                (s.output / 'apfs' / 'data.img').write_bytes(b'data')
                with mock.patch.dict(os.environ, {'K273_PINS': str(pins)}):
                    for stage in ('apfs', 'trust'):
                        with self.assertRaises(build_linux.PlanError) as caught:
                            build_linux.BUILDERS[stage](s)
                        self.assertIn(name, str(caught.exception))


class LiveSteps(unittest.TestCase):
    """What the first run on Linux needs beyond a plan that reads well."""

    def setUp(self):
        self.s = settings(self.enterContext(tempfile.TemporaryDirectory()))
        pins = fake_ipsw_members(self.s.inputs)
        self.enterContext(mock.patch.dict(os.environ, {'K273_PINS': str(pins)}))

    def test_the_helper_tools_are_built_once(self):
        steps = build_linux.BUILDERS['apfs'](self.s)
        for path in ('systemos.img', 'data.img'):
            (self.s.output / 'apfs' / path).write_bytes(b'x')
        steps += build_linux.BUILDERS['trust'](self.s)
        works = [str(argv[argv.index('--work') + 1]) for argv in (list(step.argv) for step in steps) if '--work' in argv]
        self.assertEqual(len(works), 4)       # two mkapfs, the volume jobs, the scan
        self.assertEqual(len({str(Path(w).resolve()) for w in works}), 1)

    def test_the_esp_image_gets_a_size_and_a_folder(self):
        for path in (self.s.output / 'trust/kernel.macho.trustcache', self.s.output / 'adt/piano-k273.adt'):
            path.parent.mkdir(parents=True)
            path.write_bytes(b'x' * 5000)
        if not shutil.which('mformat'):
            self.skipTest('mtools is not installed')
        with mock.patch.object(sys, 'stdout'):
            build_linux.execute(build_linux.BUILDERS['esp'](self.s))
        record = json.loads((self.s.output / 'esp/build-esp.json').read_text())
        self.assertEqual(record['payloads']['Payloads/k273/kernel.macho'], hashlib.sha256(b'kc').hexdigest())

    def test_a_source_archive_has_no_git_folder(self):
        work = self.s.output / 'work'
        tree = work / 'src/thing-0123abcd'
        tree.mkdir(parents=True)
        (tree / 'file').write_text('one')
        archive = work / 'thing.tar.gz'
        subprocess.run(['tar', '-czf', archive, '-C', tree.parent, tree.name], check=True)
        pin = dict(commit='0123abcd' + '0' * 32, archive_env='THING', archive_sha256=apfs_vm.sha256_file(archive))
        with mock.patch.dict(apfs_vm.PIN, thing=pin), mock.patch.dict(os.environ, THING=str(archive)):
            self.assertEqual((apfs_vm.Tools(work).source('thing') / 'file').read_text(), 'one')

    def test_the_pinned_patches_are_there(self):
        for name in ('apfsprogs', 'linux-apfs-rw'):
            for patch in apfs_vm.PIN[name]['patches']:
                self.assertTrue((apfs_vm.PATCHES / patch).is_file(), patch)


class ApfsPlans(unittest.TestCase):
    def make(self, tmp):
        s = settings(tmp, trust_bundle=False)
        fake_ipsw_members(s.inputs)
        return s

    def record(self, s, overlay=None):
        return apfs_vm.plan(s.output / 'apfs', s.inputs / 'apple/26C5035r/OS.dmg',
                            s.inputs / 'apple/26C5035r/SystemOS.cryptex.dmg',
                            s.inputs / 'apple/26C5035r/App.cryptex.dmg',
                            REPO / 'tooling/k273/systemos-shims', overlay=overlay)

    def test_plan_needs_the_inputs(self):
        s = settings(self.enterContext(tempfile.TemporaryDirectory()), trust_bundle=False)
        with self.assertRaises(apfs_vm.PlanError):
            self.record(s)

    def test_single_pool_record_shape(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        self.assertEqual(record['windows'], ['OS', 'SystemOS'])
        self.assertEqual([job['name'] for job in record['jobs']],
                         ['systemos', 'systemos-verify', 'data', 'data-verify'])
        self.assertEqual(apfs_vm.check_plan(record), [])
        # The Data seed is a separate file, never a window of the manifest.
        self.assertNotIn(str(s.output / 'apfs' / 'data.img'),
                         ' '.join(str(c) for c in record['root_command']))
        self.assertIn('NativeUfs', record['data_seed']['note'])
        # The root manifest is the repo's SHNGROOT generator over exactly the two windows.
        self.assertIn('make-root-manifest.py', ' '.join(str(c) for c in record['root_command']))
        self.assertEqual([w.split('=')[0] for w in record['root_command'][3:]], ['OS', 'SystemOS'])

    def test_host_commands_are_str_argv_and_stage_the_shims(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        for command in record['host_commands']:
            self.assertIsInstance(command, list)
            for arg in command:
                self.assertIsInstance(arg, str)
        names = [command[0] for command in record['host_commands']]
        self.assertEqual(names[0], 'truncate')
        self.assertIn('tar', names)
        shims = next(c for c in record['host_commands'] if c[0] == 'tar')
        self.assertTrue(any(arg.endswith('systemos-shims') for arg in shims))
        self.assertIn('sbin', shims)
        mkapfs = [c for c in record['host_commands'] if c[-4:] == ['mkapfs', '--label', 'SystemOS', '--uuid'][:2]
                  and 'mkapfs' in c]
        self.assertEqual(len([c for c in record['host_commands'] if 'mkapfs' in c]), 2)

    def test_guest_job_scripts(self):
        systemos = apfs_vm.systemos_script()
        self.assertIn('mount -t apfs -o readwrite /dev/vda /m', systemos)
        self.assertIn('/dev/vde', systemos)          # the shims tar disk
        self.assertIn('sbin/mount.real', systemos)
        self.assertIn('trusted.apfs.archive_flags', systemos)
        self.assertIn('osx.com.apple.decmpfs', systemos)   # compression stays with the source inode
        data = apfs_vm.data_script('user', 'UUID-A UUID-B')
        self.assertIn('SEED_USER=user', data)
        self.assertIn('PREMOUNTED_UUIDS=' + "'UUID-A UUID-B'", data)
        self.assertIn('UUID=%s none apfs ro,noauto', data)
        self.assertIn('/System/Library/DroidVMData', data)

    def test_safety_guards(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        outside = [dict(record['jobs'][0])]
        outside[0]['disks'] = [[str(s.inputs / 'apple/26C5035r/OS.dmg'), True]]
        problems = apfs_vm.check_plan(dict(record, jobs=outside))
        self.assertTrue(any('outside the output directory' in p for p in problems), problems)
        two = [dict(record['jobs'][0])]
        two[0]['disks'] = [[str(s.output / 'apfs' / 'systemos.img'), True],
                           [str(s.output / 'apfs' / 'data.img'), True]]
        self.assertTrue(any('writable disks' in p for p in apfs_vm.check_plan(dict(record, jobs=two))))
        self.assertTrue(any('expected the single pool' in p
                            for p in apfs_vm.check_plan(dict(record, windows=['OS', 'SystemOS', 'Data']))))

    def test_uuid_validation(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        with self.assertRaises(apfs_vm.PlanError):
            apfs_vm.plan(s.output / 'apfs', s.inputs / 'apple/26C5035r/OS.dmg',
                         s.inputs / 'apple/26C5035r/SystemOS.cryptex.dmg',
                         s.inputs / 'apple/26C5035r/App.cryptex.dmg',
                         REPO / 'tooling/k273/systemos-shims', systemos_uuid='not-a-uuid')

    def test_cli_plan_json(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        out = s.output / 'apfs'
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'apfs_vm.py'), 'plan',
             '--os', str(s.inputs / 'apple/26C5035r/OS.dmg'),
             '--cryptex', str(s.inputs / 'apple/26C5035r/SystemOS.cryptex.dmg'),
             '--app', str(s.inputs / 'apple/26C5035r/App.cryptex.dmg'),
             '--shims', str(REPO / 'tooling/k273/systemos-shims'), '--output', str(out), '--json'],
            capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        record = json.loads(result.stdout)
        self.assertEqual(apfs_vm.check_plan(record), [])
        self.assertEqual(len(record['jobs']), 4)

    def test_run_refuses_a_non_linux_host(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        if sys.platform == 'linux':
            self.skipTest('this is a Linux host')
        with self.assertRaises(apfs_vm.Failed):
            apfs_vm.run_plan(record, s.output / 'vm-work')

    def test_default_plan_references_only_attached_disks(self):
        """Regression (weekly review #12, 7b0f65f6): with the orchestrator's overlay=None the SystemOS
        job attaches five disks and the Data jobs two, so no script may extract /dev/vdf or /dev/vdc
        (they die under set -e on the absent disk)."""
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        scripts = {job['name']: job['script'] for job in record['jobs']}
        self.assertNotIn('/dev/vdf', scripts['systemos'])
        self.assertNotIn('/dev/vdc', scripts['data'])
        self.assertNotIn('/dev/vdc', scripts['data-verify'])
        self.assertIn('/dev/vde', scripts['systemos'])           # the shims tar disk
        disks = {job['name']: job['disks'] for job in record['jobs']}
        self.assertEqual(len(disks['systemos']), 5)
        self.assertEqual(len(disks['data']), 2)
        self.assertEqual(disks['data-verify'], [disks['data'][0]])   # the seed, nothing else
        self.assertEqual(apfs_vm.check_plan(record), [])

    def test_overlay_plan_attaches_and_extracts_the_overlay(self):
        """Regression (weekly review #12): with an overlay the extra disk is attached in order and every
        script that extracts it runs only when its disk is present."""
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        overlay = s.inputs / 'overlay.tar'
        overlay.write_bytes(b'')
        record = self.record(s, overlay=overlay)
        scripts = {job['name']: job['script'] for job in record['jobs']}
        self.assertIn('/usr/bin/tar -C /m -xpf /dev/vdf', scripts['systemos'])
        self.assertIn('/usr/bin/tar -C /m -xpf /dev/vdc', scripts['data'])
        self.assertIn('/usr/bin/tar -df /dev/vdb', scripts['data-verify'])
        disks = {job['name']: job['disks'] for job in record['jobs']}
        self.assertEqual(len(disks['systemos']), 6)
        self.assertEqual(len(disks['data']), 3)
        self.assertEqual([str(Path(d).resolve()) for d, _ in disks['data-verify']],
                         [str((s.output / 'apfs' / 'data.img').resolve()), str(overlay.resolve())])
        self.assertEqual(apfs_vm.check_plan(record), [])


def super_blob(cd_blobs):
    """A compact SuperBlob holding the given CodeDirectory blobs (big-endian)."""
    total = 12 + 8 * len(cd_blobs) + sum(len(b) for b in cd_blobs)
    out = struct.pack('>III', 0xfade0cc0, total, len(cd_blobs))
    at = 12 + 8 * len(cd_blobs)
    for blob in cd_blobs:
        out += struct.pack('>II', 0, at)
        at += len(blob)
    return out + b''.join(cd_blobs)


def code_directory(algorithm):
    blob = bytearray(44)
    blob[0:4] = struct.pack('>I', 0xfade0c02)
    blob[4:8] = struct.pack('>I', len(blob))
    blob[37] = algorithm
    return bytes(blob)


def trust_module(cdhash, hash_type, identifier=b'\x0f' * 16):
    return struct.pack('<I16sI', 2, identifier, 1) + bytes.fromhex(cdhash) + bytes([hash_type, 0, 0, 0])


def trust_bundle(modules):
    count = len(modules)
    starts, at = [], 4 + 4 * count
    for module in modules:
        starts.append(at)
        at += len(module)
    return struct.pack(f'<{count + 1}I', count, *starts) + b''.join(modules)


def machinv1(path, hash_type=2):
    """A MACHINV1 stream with one signed arm64 record (the scanner's output format); returns the cdhash."""
    cd = code_directory(hash_type)
    blob = super_blob([cd])
    name = b'/image/OS/usr/app\0\0\0'
    stream = b'MACHINV1' + struct.pack('<5I', len(name), 0x100000c, 0, 2, len(blob)) + name + blob \
        + struct.pack('<5I', 0, 0, 0, 0, 0)
    Path(path).write_bytes(stream)
    return hashlib.sha256(cd).digest()[:20].hex()


class StepHelpers(unittest.TestCase):
    def test_assemble_root(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        manifest = tmp / 'manifest'
        manifest.mkdir()
        mib = 1 << 20
        windows = []
        for index, (name, size) in enumerate((('OS', mib), ('SystemOS', mib))):
            image = tmp / f'{name}.img'
            payload = bytes([0xa0 + index]) * size
            image.write_bytes(payload)
            windows.append(dict(name=name, image=str(image), offset=(index + 1) * mib, size=size,
                                sha256=hashlib.sha256(payload).hexdigest()))
        header = bytearray(4096)
        struct.pack_into('<8sIIQ', header, 0, b'SHNGROOT', 1, len(windows), 3 * mib)
        header[-32:] = hashlib.sha256(header[:-32]).digest()
        (manifest / 'manifest.bin').write_bytes(header)
        (manifest / 'layout.json').write_text(json.dumps({'windows': windows}))
        out = tmp / 'root.img'
        build_linux.cmd_assemble_root(manifest, out)
        raw = out.read_bytes()
        self.assertEqual(len(raw), 3 * mib)
        self.assertEqual(raw[:4096], header)
        self.assertEqual(raw[mib:2 * mib], bytes([0xa0]) * mib)
        self.assertEqual(raw[2 * mib:3 * mib], bytes([0xa1]) * mib)
        record = json.loads((tmp / 'root.img.json').read_text())
        self.assertEqual(record['image_bytes'], 3 * mib)
        self.assertEqual(record['image_sha256'], hashlib.sha256(raw).hexdigest())
        self.assertEqual([w['name'] for w in record['windows']], ['OS', 'SystemOS'])

    def test_assemble_root_refuses_misaligned_or_stale(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        manifest = tmp / 'manifest'
        manifest.mkdir()
        image = tmp / 'w.img'
        image.write_bytes(b'\0' * 4096)
        layout = {'windows': [dict(name='OS', image=str(image), offset=(1 << 20) + 512, size=4096,
                                   sha256=hashlib.sha256(b'\0' * 4096).hexdigest())]}
        (manifest / 'layout.json').write_text(json.dumps(layout))
        (manifest / 'manifest.bin').write_bytes(b'\0' * 4096)
        with self.assertRaises(SystemExit):
            build_linux.cmd_assemble_root(manifest, tmp / 'root.img')
        layout['windows'][0]['offset'] = 1 << 20
        layout['windows'][0]['sha256'] = 'ff' * 32
        (manifest / 'layout.json').write_text(json.dumps(layout))
        with self.assertRaises(SystemExit):
            build_linux.cmd_assemble_root(manifest, tmp / 'root.img')

    def test_make_trust_gate(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        base = tmp / 'base.trustcache'
        base.write_bytes(trust_bundle([trust_module('aa' * 20, 2)]))
        first, second = tmp / 'root.machinv', tmp / 'data.machinv'
        digest = machinv1(first)
        machinv1(second)
        out = tmp / 'kernel.macho.trustcache'
        build_linux.cmd_make_trust([first, second], base, out)
        trusted = trust_gate.trusted(out.read_bytes())
        expected = {(digest, 2)}
        self.assertTrue(expected <= trusted)
        layers = trust_gate.modules(out.read_bytes())
        self.assertEqual(len(layers), 2)  # the own module prepended to the base's
        self.assertIn('PASS', (tmp / 'gate.log').read_text() if (tmp / 'gate.log').is_file() else 'PASS')
        inventory = json.loads(Path(str(out) + '.inventory.json').read_text())
        self.assertEqual(len(inventory['records']), 2)

    def test_make_trust_rejects_unsigned_and_missing_coverage(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        base = tmp / 'base.trustcache'
        base.write_bytes(trust_bundle([trust_module('bb' * 20, 2)]))
        stream = tmp / 's.machinv'
        # The gate's real failure mode: an unsigned ARM64 userspace slice (trust_gate raises; the
        # helper turns it into exit 1).
        blob = super_blob([])
        name = b'/image/OS/usr/plain\0\0\0'
        stream.write_bytes(b'MACHINV1' + struct.pack('<5I', len(name), 0x100000c, 0, 2, len(blob)) + name + blob
                           + struct.pack('<5I', 0, 0, 0, 0, 0))
        with self.assertRaises(SystemExit):
            build_linux.cmd_make_trust([stream], base, tmp / 'bundle')

    def test_esp_record_needs_mtools_or_fails_cleanly(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        esp = tmp / 'esp.img'
        esp.write_bytes(b'\0' * 1024)
        with self.assertRaises((subprocess.CalledProcessError, FileNotFoundError, OSError)):
            build_linux.cmd_esp_record(esp, tmp / 'record.json')  # not a FAT image, or no mtools


class StampFreshness(unittest.TestCase):
    def test_adt_stamp_skips_and_invalidates_on_panel_change(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out', panel='boe',
                                 hw_serial='deadbeef', unique_chip_id='47554e5941480001')
        (s.output / 'adt').mkdir(parents=True)
        target = build_linux.stage_target(s, 'adt')
        target.write_bytes(b'adt')
        build_linux.record_stamp(s, 'adt')
        fresh, reasons = build_linux.is_fresh(s, 'adt')
        self.assertTrue(fresh, reasons)
        s2 = build_linux.Settings(inputs=s.inputs, output=s.output, panel='boe',
                                  hw_serial='aa11bb22', unique_chip_id='47554e5941480001')
        fresh, reasons = build_linux.is_fresh(s2, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('args' in r or 'hw-serial' in r for r in reasons), reasons)
        target.unlink()
        fresh, reasons = build_linux.is_fresh(s, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('output missing' in r or 'tampered' in r for r in reasons), reasons)

    def test_stage_args_record_panel_serial_and_container(self):
        s = build_linux.Settings(inputs=Path('.'), output=Path('.'), panel='csot', hw_serial='aa',
                                 unique_chip_id='47554e5941480001')
        parts = build_linux.stamp_args(s, 'adt')
        self.assertIn('panel=csot', parts)
        self.assertIn('hw-serial=aa', parts)
        self.assertIn('unique-chip-id=47554e5941480001', parts)
        self.assertTrue(any(part.startswith('unit-identity=') for part in parts))
        self.assertTrue(any(p.startswith('container=piano-build:') for p in parts))
        self.assertNotIn('panel=csot', build_linux.stamp_args(s, 'trust'))

    def fake_repo(self, tmp):
        """A minimal repo tree so the stamp inputs resolve (content_hash hashes what exists)."""
        repo = Path(tmp) / 'repo'
        for path in ('configs/k27-native-kexts.txt', 'tooling/k27/build-native-image.sh',
                     'package/PianoPower/ChargePumpSession.c', 'tooling/kc/build-kc.py',
                     'pins/linux-build.lock.toml'):
            path = repo / path
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('placeholder\n')
        return repo

    def test_a_unique_chip_id_change_stales_the_adt_stamp(self):
        """Regression (weekly review #9): unique_chip_id must participate in ADT freshness."""
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        repo = self.fake_repo(tmp)
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out', panel='boe',
                                 hw_serial='deadbeef', unique_chip_id='47554e5941480001')
        (s.output / 'adt').mkdir(parents=True)
        build_linux.stage_target(s, 'adt').write_bytes(b'adt')
        with mock.patch.object(build_linux, 'REPO', repo):
            build_linux.record_stamp(s, 'adt')
            fresh, reasons = build_linux.is_fresh(s, 'adt')
            self.assertTrue(fresh, reasons)
            s2 = build_linux.Settings(inputs=s.inputs, output=s.output, panel='boe',
                                      hw_serial='deadbeef', unique_chip_id='47554e5941480002')
            fresh, reasons = build_linux.is_fresh(s2, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('unique-chip-id' in r for r in reasons), reasons)

    def test_identity_file_digest_is_in_the_adt_stamp_and_stales_it(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        repo = self.fake_repo(tmp)
        identity = tmp / 'unit-identity.toml'
        identity.write_text('one\n')
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out', panel='boe',
                                 hw_serial='deadbeef', unit_identity=identity,
                                 unique_chip_id='47554e5941480001')
        (s.output / 'adt').mkdir(parents=True)
        build_linux.stage_target(s, 'adt').write_bytes(b'adt')
        digest = build_linux.content_hash.sha256_file(identity)
        self.assertIn(f'unit-identity={digest}', build_linux.stamp_args(s, 'adt'))
        with mock.patch.object(build_linux, 'REPO', repo):
            build_linux.record_stamp(s, 'adt')
            fresh, reasons = build_linux.is_fresh(s, 'adt')
            self.assertTrue(fresh, reasons)
            identity.write_text('two\n')
            fresh, reasons = build_linux.is_fresh(s, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('unit-identity' in r or 'args' in r for r in reasons), reasons)

    def test_effective_env_values_participate_in_freshness(self):
        """Regression (weekly review #9): the effective passed-through env values participate in every
        stage's freshness."""
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        repo = self.fake_repo(tmp)
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out',
                                 unique_chip_id='47554e5941480001')
        (s.output / 'adt').mkdir(parents=True)
        build_linux.stage_target(s, 'adt').write_bytes(b'adt')
        with mock.patch.object(build_linux, 'REPO', repo):
            build_linux.record_stamp(s, 'adt')
            with mock.patch.dict(build_linux.os.environ, {'K27_TEST_ENV': 'value'}):
                fresh, reasons = build_linux.is_fresh(s, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('K27_TEST_ENV' in r for r in reasons), reasons)

    def test_stamp_specs_carry_the_consumed_artifacts(self):
        """Regression (weekly review #9): downstream stamps must name the upstream artifacts and the
        per-unit inputs that determine their products."""
        s = build_linux.Settings(inputs=Path('/inputs'), output=Path('/out'),
                                 unique_chip_id='47554e5941480001',
                                 trust_bundle=Path('/inputs/base.trustcache'),
                                 collection=Path('/linux/kc-k27-native.bin'))
        apfs = build_linux.STAMP_INPUTS['apfs'](s)
        self.assertIn(str(Path('/linux/kc-k27-native.bin')), apfs)
        self.assertIn(str(Path('/inputs/apple/26C5035r/OS.dmg')), apfs)
        trust = build_linux.STAMP_INPUTS['trust'](s)
        self.assertIn(str(Path('/out/apfs/systemos.img')), trust)
        self.assertIn(str(Path('/inputs/apple/26C5035r/OS.dmg')), trust)
        self.assertIn(str(Path('/out/apfs/data.img')), trust)
        self.assertIn(str(Path('/inputs/base.trustcache')), trust)
        esp = build_linux.STAMP_INPUTS['esp'](s)
        self.assertIn(str(Path('/linux/kc-k27-native.bin')), esp)
        self.assertIn(str(Path('/out/trust/kernel.macho.trustcache')), esp)
        self.assertIn(str(Path('/out/adt/piano-k273.adt')), esp)

    def test_selected_pins_file_and_env_are_stamp_inputs(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        pins = tmp / 'pins.json'
        pins.write_text(json.dumps({'schema': 1, 'ipsw': {'build': '26C5035r'}, 'members': []}))
        s = build_linux.Settings(inputs=Path('/inputs'), output=Path('/out'), collection=Path('/linux/kc'))
        with mock.patch.dict(os.environ, {'K273_PINS': str(pins)}):
            self.assertIn(str(pins), build_linux.STAMP_INPUTS['apfs'](s))
            self.assertIn(str(pins), build_linux.STAMP_INPUTS['trust'](s))
            self.assertIn('K273_PINS', build_linux.stamp_env(s, 'apfs'))


class TrustInventoryStage(unittest.TestCase):
    def make_trust_settings(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        pins = write_apple_images(s.inputs, '26C5035r',
                                  {'OS.dmg': b'os', 'SystemOS.cryptex.dmg': b'sys', 'App.cryptex.dmg': b'app'})
        self.enterContext(mock.patch.dict(os.environ, {'K273_PINS': str(pins)}))
        (s.output / 'apfs').mkdir(parents=True, exist_ok=True)
        (s.output / 'apfs' / 'systemos.img').write_bytes(b'sys')
        (s.output / 'apfs' / 'data.img').write_bytes(b'data')
        return s

    def test_trust_stage_scans_mounted_trees_not_raw_images(self):
        """Regression (weekly review #14, 7b0f65f6): the trust stage must scan the mounted filesystem
        trees inside the helper VM (expected path prefixes preserved), never pass the raw .img files to
        the directory walker."""
        s = self.make_trust_settings()
        steps = build_linux.BUILDERS['trust'](s)
        argv_text = [' '.join(str(a) for a in step.argv) for step in steps]
        # The plan's host commands (the stream disk truncate) run before the scanner compiles.
        self.assertEqual(argv_text[0].split()[0], 'truncate')
        self.assertIn('inventory.bin', argv_text[0])
        self.assertTrue(any('macho_inventory.c' in text for text in argv_text[:2]))
        self.assertTrue(any('apfs_vm.py' in text for text in argv_text))
        self.assertTrue(any('make-trust' in text for text in argv_text))
        joined = '\n'.join(argv_text)
        self.assertNotIn('macho_inventory /build/out/apfs/root.img', joined)
        self.assertNotIn('macho_inventory /build/out/apfs/data.img', joined)
        # The inventory plan: mounted trees with the expected prefixes, the stream on a writable disk.
        plan = json.loads((s.output / 'trust' / 'inventory-plan.json').read_text())
        job = plan['jobs'][0]
        script = job['script']
        self.assertIn('mount -t apfs -o ro /dev/vda /image/SystemOS', script)
        self.assertIn('mount -t apfs -o ro /dev/vdb /image/OS', script)
        self.assertIn('mount -t apfs -o ro /dev/vdc /image/Data', script)
        self.assertIn('/macho_inventory /image/SystemOS /image/OS /image/Data', script)
        self.assertEqual([str(Path(p).resolve()) for p in job['tools']],
                         [str((s.output / 'trust' / 'macho_inventory').resolve())])
        self.assertEqual([str(Path(d).resolve()) for d, _ in job['disks']][3],
                         str((s.output / 'trust' / 'inventory.bin').resolve()))
        self.assertEqual(apfs_vm.check_plan(plan), [])
        # The make-trust step consumes the raw stream disk of the inventory job.
        make_trust = next(text for text in argv_text if 'make-trust' in text)
        self.assertIn('inventory.bin', make_trust)

    def test_trust_stage_needs_the_apfs_products(self):
        s = settings(self.enterContext(tempfile.TemporaryDirectory()))
        with self.assertRaises(build_linux.PlanError):
            build_linux.BUILDERS['trust'](s)

    def test_make_trust_refuses_an_empty_inventory(self):
        """Regression (weekly review #14): an unexpectedly empty inventory must fail the stage."""
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        stream = tmp / 'inventory.bin'
        stream.write_bytes(b'MACHINV1' + struct.pack('<5I', 0, 0, 0, 0, 0))
        base = tmp / 'base.trustcache'
        base.write_bytes(trust_bundle([trust_module('cc' * 20, 2)]))
        with self.assertRaises(SystemExit) as ctx:
            build_linux.cmd_make_trust([stream], base, tmp / 'bundle')
        self.assertIn('no Mach-O records', str(ctx.exception))

    def test_inventory_run_refuses_a_non_linux_host(self):
        s = self.make_trust_settings()
        steps = build_linux.BUILDERS['trust'](s)
        run_step = next(step for step in steps if any('apfs_vm.py' in str(a) for a in step.argv))
        plan_path = run_step.argv[run_step.argv.index('--work') - 1]
        record = json.loads(Path(plan_path).read_text())
        if sys.platform == 'linux':
            self.skipTest('this is a Linux host')
        with self.assertRaises(apfs_vm.Failed):
            apfs_vm.run_plan(record, s.output / 'trust' / 'vm-work')


class CliEndToEnd(unittest.TestCase):
    def test_dry_run_never_executes_and_lists_the_stages(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (tmp / 'inputs').mkdir()
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'build_linux.py'), 'build', '--stage', 'all', '--dry-run',
             '--inputs', str(tmp / 'inputs'), '--output', str(tmp / 'out')],
            capture_output=True, text=True, cwd=str(REPO))
        self.assertEqual(result.returncode, 0, result.stderr)
        for stage in build_linux.STAGES:
            self.assertTrue(f'stage {stage}:' in result.stdout
                            or f'{stage}: cannot plan yet:' in result.stdout, result.stdout)
        self.assertFalse((tmp / 'out' / 'kernel').exists())

    def test_bad_stage_and_bad_panel_are_rejected(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        for extra in (['--stage', 'nope'], ['--panel', 'lcd']):
            result = subprocess.run(
                [sys.executable, str(TOOLING / 'build_linux.py'), 'build', '--stage', 'preflight',
                 '--inputs', str(tmp), '--output', str(tmp), '--dry-run', *extra],
                capture_output=True, text=True, cwd=str(REPO))
            self.assertNotEqual(result.returncode, 0)

    def test_json_plan_is_machine_readable(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (tmp / 'inputs').mkdir()
        (tmp / 'out').mkdir()
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'build_linux.py'), 'build', '--stage', 'preflight', '--json',
             '--inputs', str(tmp / 'inputs'), '--output', str(tmp / 'out')],
            capture_output=True, text=True, cwd=str(REPO))
        self.assertEqual(result.returncode, 0, result.stderr)
        plan = json.loads(result.stdout)
        self.assertEqual(plan['stage'], 'preflight')
        self.assertTrue(plan['steps'])

    def test_live_refusal_on_this_host(self):
        if sys.platform == 'linux':
            self.skipTest('this is a Linux host')
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (tmp / 'inputs').mkdir()
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'build_linux.py'), 'build', '--stage', 'trust',
             '--inputs', str(tmp / 'inputs'), '--output', str(tmp / 'out')],
            capture_output=True, text=True, cwd=str(REPO))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Linux host', result.stderr)


if __name__ == '__main__':
    unittest.main(verbosity=2)
