#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang
"""The account setup in place: PianoHelper runs the boot step, the installer brings and takes it, the Linux build's Data volume
gets the account and a finished setup, and that volume's first start leaves every account at its desktop."""
import importlib.util
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path[:0] = [str(HERE), str(REPO / 'tooling/linux-build'), str(REPO / 'tooling/userland')]
import apfs_vm  # noqa: E402
import build_linux  # noqa: E402
import test_account_seed  # noqa: E402
import test_setup_pages  # noqa: E402

seed = test_account_seed.seed
UNIT, PROGRAM = 'piano-setup-pages', '/usr/local/libexec/piano-setup-pages'


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    loaded = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(loaded)
    return loaded


startup = module('startup_jobs', REPO / 'tooling/userland/test-startup-jobs.py')
fixtures = startup.fixtures   # tooling/userland/test-stage.py


@unittest.skipUnless(sys.platform == 'darwin', 'PianoHelper and the uchg flag are macOS')
class OnTheTablet(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix='setup-wiring-')
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name).resolve()

    def test_the_helper_runs_the_step_once_a_boot_and_again_after_a_failure(self):
        [row] = [r for r in (REPO / 'tooling/userland/startup-jobs/tasks.h').read_text().split('{ .scope = ')
                 if f'"com.unixnu.{UNIT}"' in r]
        self.assertTrue(row.startswith('SYSTEM,'))
        self.assertIn(f'{{"{PROGRAM}", NULL}}', row)
        flags = re.search(r'\.flags = ([A-Z_ |]+)', row)[1]
        tablet = test_setup_pages.Tablet(self.tmp)
        self.addCleanup(tablet.erase)
        tablet.finished.touch()
        log = self.tmp / 'log'
        # The first run meets macOS emptying the folder.
        tablet.stub('chflags', f'echo run >> "{log}"; [ -e "{log}.2" ] || {{ touch "{log}.2"; rm -f "$2"; }}; exec /usr/bin/chflags "$@"')
        step = fixtures.write(self.tmp / 'step', f'#!/bin/sh\nPATH="{tablet.path}" PIANO_USERLAND_ROOT="{tablet.root}" '
                              f'exec /bin/sh "{test_setup_pages.SCRIPT}"\n', 0o755)
        case = startup.StartupJobs()
        case.tmp = self.tmp
        _, helper = case.runtime('helper', [('setup', flags, 0, 0, [step])])
        for _ in range(2):   # a helper launchd starts again in the same boot has nothing left to do
            with subprocess.Popen([helper, 'session'], start_new_session=True) as process:
                case.await_lines(log, {'run': 2}, seconds=20)
                time.sleep(0.5)
                process.terminate()
                self.assertEqual(process.wait(timeout=10), 0)
        self.assertEqual(log.read_text().split(), ['run', 'run'])
        self.assertFalse(tablet.asked())
        with self.assertRaises(PermissionError):
            tablet.pages.write_text('')

    def test_the_installer_brings_the_step_and_takes_its_file_back(self):
        stage = fixtures.stage
        plan = stage.load_manifest(REPO / 'configs/userland.toml')
        [unit] = [u for u in plan['units'] if u['name'] == UNIT]
        self.assertTrue(unit['on'] and unit['default_on'])
        none = stage.load_manifest(REPO / 'configs/userland-none.toml')
        kits = [dict(plan, units=[unit]), none]
        kits = [stage.staging_tree(kit, stage.build_all(kit, self.tmp / f'build{i}')) for i, kit in enumerate(kits)]
        for shell in fixtures.SHELLS:
            for changed in (False, True):
                with self.subTest(shell=shell, changed=changed):
                    rig = fixtures.Rig(self.tmp / f'{Path(shell).name}-{changed}', shell)
                    fixtures.write(rig.tmp / 'bin/profiles', '#!/bin/sh\nexit 0\n', 0o755)
                    pages = rig.root(f'/Library/Managed Preferences/{test_setup_pages.DOMAIN}.plist')
                    self.addCleanup(lambda p=pages: p.exists() and subprocess.run(['chflags', 'nouchg', p]))
                    fixtures.write(rig.root('/private/var/db/.AppleSetupDone'), '')
                    stage.sync_tree(rig.tmp / 'stage', kits[0])
                    code, out = rig.run('--boot')
                    self.assertEqual(code, 0, out)
                    self.assertFalse(pages.exists())   # files only: the step is PianoHelper's
                    subprocess.run(['/bin/sh', rig.root(PROGRAM)], env=rig.env, check=True, capture_output=True, timeout=30)
                    self.assertTrue(pages.exists())
                    code, out = rig.run('--check')
                    self.assertEqual(code, 0, out)
                    if changed:
                        rig.root(PROGRAM).write_text('#!/bin/sh\nexit 0\n')
                    stage.sync_tree(rig.tmp / 'stage', kits[1])
                    code, out = rig.run('--live')
                    receipt = rig.root('/private/var/db/piano-userland/receipt.tsv').read_text()
                    if changed:   # the file would be left with nobody to take it away: the unit stays
                        self.assertNotEqual(code, 0, out)
                        self.assertIn('could not be given back', out)
                        self.assertTrue(pages.exists() and PROGRAM in receipt)
                    else:
                        self.assertEqual(code, 0, out)
                        self.assertFalse(pages.exists() or rig.root(PROGRAM).exists() or PROGRAM in receipt)


class MadeDataVolume(unittest.TestCase):
    """build_linux.py's apfs stage, its plan and run_plan(), with the guest played by this host's shell on folders."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix='setup-data-')
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name).resolve()
        self.volume, self.os = self.tmp / 'volume', self.tmp / 'os'
        self.volume.mkdir()
        template = self.os / 'System/Library/Templates/Data'
        for path, data in test_account_seed.ORIGINALS.items():
            fixtures.write(template / path, data)
        fixtures.write(template / f'{seed.TEMPLATE}/Non_localized/.CFUserTextEncoding', '0x0:0')
        fixtures.write(template / f'{seed.TEMPLATE}/zh_CN.lproj/Documents/.localized', '')
        fixtures.write(template / f'{seed.TEMPLATE}/English.lproj/Wrong', '')
        inputs = self.tmp / 'inputs'
        for name in ('OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg'):
            fixtures.write(inputs / 'apple/26C91' / name, b'')
        patcher = mock.patch.object(build_linux.preflight, 'image_problems', return_value=[])
        patcher.start()
        self.addCleanup(patcher.stop)
        self.recipe = fixtures.write(self.tmp / 'recipe.toml', '[settings]\nuser = "local"\npassword = "hidden-word"\n')
        self.settings = build_linux.Settings(inputs=inputs, output=self.tmp / 'out', collection=fixtures.write(inputs / 'kc-k27-native.bin', b'kc'))

    def guest(self, tools, name, script, disks, log, extra=()):
        """The Data jobs for real; the SystemOS ones are not this test's."""
        self.jobs.append(name)
        for path, _ in disks:
            self.assertTrue(Path(path).is_file(), f'{name}: {path}')
        if name.startswith('systemos'):
            return
        first = self.volume if name.startswith('data') else self.os
        for index, (path, _) in enumerate(disks):
            script = script.replace(f'/dev/vd{"abcd"[index]}', path)
        script = re.sub(r'(?<![\w/$])/os\b', str(self.os), re.sub(r'(?<![\w/$])/m\b', str(first), script))
        script = script.replace(f'mkdir {self.os}', ':').replace('/usr/bin/tar -df', 'compare')
        script = 'mount() { :; }\numount() { :; }\nchown() { echo "$*" >> "$OWNERS"; }\n' \
                 'compare() { "$PYTHON" -c "$COMPARE" "$1"; }\n' + script
        compare = ('import os, sys, tarfile\nfor e in tarfile.open(sys.argv[1]):\n'
                   '    assert os.readlink(e.name) == e.linkname if e.issym() else '
                   '(open(e.name, "rb").read(), os.stat(e.name).st_mode & 0o777) == (tarfile.open(sys.argv[1]).extractfile(e.name).read(), e.mode)')
        result = subprocess.run(['/bin/bash', '-c', script], capture_output=True, text=True, timeout=60, env={
            'PATH': '/usr/bin:/bin', 'COPYFILE_DISABLE': '1', 'OWNERS': str(self.tmp / 'owners'), 'PYTHON': sys.executable, 'COMPARE': compare})
        self.assertEqual(result.returncode, 0, f'{name}: {result.stderr}')

    def build(self, account):
        """Plan and run as `build_linux.py build --stage apfs` does, up to the guest."""
        self.jobs = []
        self.settings.account = account
        steps = build_linux.stage_apfs(self.settings)
        text = json.dumps([[str(a) for a in step.argv] for step in steps])
        plan = self.settings.output / 'apfs/apfs-plan.json'
        self.assertNotIn('hidden-word', text + plan.read_text())
        record = json.loads(plan.read_text())
        self.assertEqual(apfs_vm.check_plan(record), [])
        for name in ('systemos.img', 'data.img', 'shims.tar'):
            (plan.parent / name).write_bytes(b'')
        with mock.patch.multiple(apfs_vm, job=self.guest, guest_root=lambda *a: self.tmp,
                                 Tools=lambda *a: mock.Mock(apfsck=lambda: '/usr/bin/true')), \
                mock.patch.object(apfs_vm.sys, 'platform', 'linux'):
            apfs_vm.run_plan(record, self.tmp / 'work', kernel='k', headers='h')
        return plan.parent

    def test_without_a_recipe_setup_assistant_makes_the_account(self):
        self.build(None)
        self.assertEqual(self.jobs, ['systemos', 'systemos-verify', 'data', 'data-verify'])
        self.assertFalse((self.volume / seed.DONE).exists())
        self.assertFalse(any((self.volume / 'Users').iterdir()))

    def test_the_account_of_the_recipe_is_there_and_goes_to_its_desktop(self):
        out = self.build(self.recipe)
        self.assertEqual(self.jobs, ['systemos', 'systemos-verify', 'account-originals', 'data', 'data-verify'])
        self.assertTrue((self.volume / seed.DONE).exists())
        record = plistlib.loads((self.volume / f'{seed.USERS}/local.plist').read_bytes())
        self.assertEqual((record['uid'], record['home']), (['501'], ['/' + test_account_seed.HOME]))
        admin = plistlib.loads((self.volume / seed.ADMIN).read_bytes())
        self.assertEqual((admin['gid'], admin['users']), (['80'], ['root', 'local']))   # the template's group, one more member
        home = self.volume / 'Users/local'
        self.assertTrue((home / '.CFUserTextEncoding').exists() and (home / 'Documents/.localized').exists())
        self.assertFalse((home / 'Wrong').exists())
        self.assertEqual(plistlib.loads((home / seed.GLOBAL).read_bytes())['AppleAntiAliasingThreshold'], 4)
        self.assertEqual((home.stat().st_mode & 0o777, (self.tmp / 'owners').read_text()), (0o750, '-R 501:20 Users/local\n'))
        # The password's verifier is private, and nothing else of the account stays behind.
        self.assertEqual((out / 'data.img').stat().st_mode & 0o777, 0o600)
        self.assertEqual(list(out.glob('account-*.tar')), [])
        if sys.platform != 'darwin':
            return
        # The first start of that volume, and the ones after an account was added and macOS changed.
        (self.tmp / 'tablet').mkdir()
        tablet = test_setup_pages.Tablet(self.tmp / 'tablet')
        shutil.rmtree(tablet.root)
        tablet.root.symlink_to(self.volume)
        self.addCleanup(tablet.erase)
        for _ in range(3):
            self.assertEqual(tablet.start().returncode, 0)
            self.assertFalse(tablet.asked())

    def test_a_failed_guest_leaves_no_account_files(self):
        guest = self.guest
        self.guest = lambda tools, name, *a, **k: guest(tools, name, *a, **k) if name != 'data' else self.fail('the guest died')
        with self.assertRaisesRegex(AssertionError, 'the guest died'):
            self.build(self.recipe)
        self.assertEqual(list((self.settings.output / 'apfs').glob('account-*.tar')), [])

    def test_a_faulty_recipe_stops_the_plan_and_a_changed_one_stales_the_stage(self):
        self.recipe.write_text('[settings]\nuser = "root"\npassword = "hidden-word"\n')
        self.settings.account = self.recipe
        with self.assertRaisesRegex(build_linux.PlanError, 'root is an account or folder of macOS'):
            build_linux.stage_apfs(self.settings)
        self.assertIn(str(self.recipe), build_linux.STAMP_INPUTS['apfs'](self.settings))

    def test_an_extra_overlay_keeps_its_own_disk(self):
        apple = self.settings.inputs / 'apple/26C91'
        extra = fixtures.write(self.tmp / 'extra.tar', b'')
        record = apfs_vm.plan(self.tmp / 'both', *(apple / f'{n}.dmg' for n in ('OS', 'SystemOS.cryptex', 'App.cryptex')),
                              REPO / 'tooling/k273/systemos-shims', overlay=extra, account=self.recipe)
        jobs = {job['name']: job for job in record['jobs']}
        for name, letters in (('data', 'cd'), ('data-verify', 'bc')):
            self.assertEqual([Path(d).name for d, _ in jobs[name]['disks'][-2:]], ['extra.tar', 'account-overlay.tar'])
            for letter in letters:
                self.assertRegex(jobs[name]['script'], rf'/usr/bin/tar .*/dev/vd{letter}\n')


if __name__ == '__main__':
    unittest.main()
