#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise signed .bundle quarantine with the real macOS codesign on scratch roots."""
import importlib.util
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location('userland_test_fixtures', HERE / 'test-stage.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)
BUNDLE = '/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle'
STATE = '/private/var/db/piano-userland'
EXE = 'Contents/MacOS/NativeAdrenoMetal'
BACKUP = EXE + '.pre-c176.bak'
RETIRING = 'Contents/Resources/OldOnly/retired.bin'
CODESIGN = '/usr/bin/codesign'


def signed_bundle(root, release):
    bundle = root / f'v{release}/NativeAdrenoMetal.bundle'
    exe = bundle / EXE
    exe.parent.mkdir(parents=True)
    binary = fixtures.build_c(root, f'fixture-{release}', f'int main(void) {{ return {release}; }}\n')
    shutil.copy2(binary, exe)
    fixtures.write(bundle / 'Contents/Info.plist', plistlib.dumps({
        'CFBundleExecutable': 'NativeAdrenoMetal', 'CFBundleIdentifier': 'com.example.NativeAdrenoMetal',
        'CFBundlePackageType': 'BNDL',
    }))
    fixtures.write(bundle / 'Contents/Resources/gpu.bin', bytes([release]))
    fixtures.write(bundle / 'Contents/Resources/staged.bak', b'a real staged resource')
    if release == 1:
        fixtures.write(bundle / RETIRING, b'old signed resource')
    else:
        fixtures.write(bundle / 'Contents/Resources/new.bin', b'new signed resource')
    subprocess.run([CODESIGN, '--force', '--sign', '-', bundle], check=True, timeout=60)
    return bundle


def stage_bundle(rig, source):
    rows = []
    for path in sorted(source.rglob('*')):
        if path.is_file():
            inside = path.relative_to(source).as_posix()
            data = path.read_bytes()
            rows.append((dict(unit='native-metal', name=path.name, kind='file', on=True,
                              owner='root:wheel', mode=f'{path.stat().st_mode & 0o7777:04o}',
                              sha256=fixtures.sha(data), staged=f'files/native-metal/{inside}',
                              dest=f'{BUNDLE}/{inside}'), data))
    tree = fixtures.stage.staging_tree({}, rows)
    fixtures.stage.sync_tree(rig.tmp / 'stage', tree)
    return b''.join(line for line in tree['manifest.tsv'][0].splitlines(keepends=True) if not line.startswith(b'#'))


def snapshot(bundle):
    return {path.relative_to(bundle): None if path.is_dir() else path.read_bytes() for path in bundle.rglob('*')}


@unittest.skipUnless(Path(CODESIGN).is_file(), 'requires macOS codesign')
class BundleQuarantine(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix='signed-bundle-fixture-')
        cls.addClassCleanup(temp.cleanup)
        cls.old = signed_bundle(Path(temp.name), 1)
        cls.new = signed_bundle(Path(temp.name), 2)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='userland-bundle-quarantine-')
        self.addCleanup(tmp.cleanup)
        self.rig = fixtures.Rig(Path(tmp.name), '/bin/sh')
        self.bundle = self.rig.root(BUNDLE)
        self.quarantine = self.bundle.parent / '.piano-bundle-quarantine'
        self.receipt = self.rig.root(STATE + '/receipt.tsv')
        self.old_receipt = stage_bundle(self.rig, self.old)
        self.install('--boot')

    def install(self, mode):
        status, output = self.rig.run(mode, umask=0o077)
        self.assertEqual(status, 0, output)
        return output

    def verify(self):
        return subprocess.run([CODESIGN, '--verify', '--deep', '--strict', self.bundle],
                              capture_output=True, text=True, timeout=60)

    def assert_bundle(self, expected):
        result = self.verify()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(snapshot(self.bundle), snapshot(expected))

    def test_live_upgrade_recovers_the_pad1_backup_and_other_extras(self):
        extras = {
            BACKUP: b'old executable bytes',
            'Contents/Resources/gpu.bin.orig': b'older resource',
            'Contents/Resources/gpu.bin~': b'editor backup',
            'Contents/Resources/.notes/space and\nnewline': b'unmanifested directory contents',
            'Contents/Resources/new.bin/old-copy': b'directory at a new file path',
            'Contents/MacOS/NativeAdrenoMetal.piano-new': b'pre-existing temporary name',
        }
        fixtures.write(self.bundle / BACKUP, extras[BACKUP], 0o640)
        failed = self.verify()
        self.assertNotEqual(failed.returncode, 0)
        self.assertIn('a sealed resource is missing or invalid', failed.stderr)
        for path, data in extras.items():
            fixtures.write(self.bundle / path, data, 0o640)
        outside = fixtures.write(self.bundle.parent / 'unmanaged.bundle/keep.bak', b'outside the managed bundle')
        (self.bundle / 'Contents/Resources/stray-link').symlink_to(outside)
        status, output = self.rig.run('--check')
        self.assertEqual(status, 1, output)
        self.assertTrue((self.bundle / BACKUP).is_file())
        self.assertFalse(self.quarantine.exists())

        new_receipt = stage_bundle(self.rig, self.new)
        output = self.install('--live')
        self.assert_bundle(self.new)
        self.assertEqual(self.receipt.read_bytes(), new_receipt)
        self.assertEqual(outside.read_bytes(), b'outside the managed bundle')
        for path, data in extras.items():
            saved, = self.quarantine.glob(f'*/{path}')
            self.assertEqual(saved.read_bytes(), data)
            self.assertEqual(saved.stat().st_mode & 0o777, 0o640)
        saved_link, = self.quarantine.glob('*/Contents/Resources/stray-link')
        self.assertEqual(os.readlink(saved_link), str(outside))
        note = f'{BUNDLE}/{BACKUP}: quarantined unmanifested bundle entry at '
        self.assertIn(note, output)
        self.assertIn(note, self.rig.root(STATE + '/last.txt').read_text())

    def test_boot_and_rollback_keep_distinct_backups_with_the_same_name(self):
        self.rig.shell = '/bin/dash'
        stage_bundle(self.rig, self.new)
        fixtures.write(self.bundle / BACKUP, b'before upgrade')
        self.install('--boot')
        self.assert_bundle(self.new)
        fixtures.write(self.bundle / BACKUP, b'before rollback')
        stage_bundle(self.rig, self.old)
        self.install('--live')
        self.assert_bundle(self.old)
        self.assertEqual(self.receipt.read_bytes(), self.old_receipt)
        self.assertEqual(sorted(path.read_bytes() for path in self.quarantine.glob(f'*/{BACKUP}')),
                         [b'before rollback', b'before upgrade'])
        before = set(self.quarantine.iterdir())
        self.assertNotIn('quarantined', self.install('--boot'))
        self.assertEqual(set(self.quarantine.iterdir()), before)

    def test_failed_quarantine_keeps_payload_and_receipt_and_can_retry(self):
        stray = fixtures.write(self.bundle / BACKUP, b'preserve me')
        unrelated = self.rig.tmp / 'unrelated'
        unrelated.mkdir()
        self.quarantine.symlink_to(unrelated, target_is_directory=True)
        stage_bundle(self.rig, self.new)
        before = snapshot(self.bundle)
        status, output = self.rig.run('--live')
        self.assertEqual(status, 1, output)
        self.assertIn('could not quarantine unmanifested bundle entry', output)
        self.assertEqual(snapshot(self.bundle), before)
        self.assertEqual(self.receipt.read_bytes(), self.old_receipt)
        self.assertFalse(list(unrelated.iterdir()))
        self.quarantine.unlink()
        self.install('--live')
        self.assert_bundle(self.new)
        saved, = self.quarantine.glob(f'*/{BACKUP}')
        self.assertEqual(saved.read_bytes(), b'preserve me')
        self.assertFalse(stray.exists())

    def test_changed_receipt_member_blocks_retirement_before_quarantine(self):
        fixtures.write(self.bundle / RETIRING, b'changed by the owner')
        stray = fixtures.write(self.bundle / BACKUP, b'manual backup')
        stage_bundle(self.rig, self.new)
        before = snapshot(self.bundle)
        for mode in ('--check-retirements', '--live'):
            status, output = self.rig.run(mode)
            self.assertEqual(status, 1, output)
            self.assertIn('changed signed-bundle retirement refused', output)
            self.assertEqual(snapshot(self.bundle), before)
            self.assertEqual(self.receipt.read_bytes(), self.old_receipt)
            self.assertTrue(stray.is_file())
            self.assertFalse(self.quarantine.exists())

    def test_retry_after_a_partial_quarantine(self):
        second = 'Contents/Resources/second.orig'
        fixtures.write(self.bundle / BACKUP, b'first move')
        fixtures.write(self.bundle / second, b'failed move')
        shim = fixtures.write(self.rig.tmp / 'bin/mv', '''#!/bin/sh
case "$3" in */.piano-bundle-quarantine/*/second.orig) exit 1 ;; esac
exec /bin/mv "$@"
''', 0o755)
        stage_bundle(self.rig, self.new)
        original_exe = (self.bundle / EXE).read_bytes()
        status, output = self.rig.run('--live')
        self.assertEqual(status, 1, output)
        self.assertIn(f'{BUNDLE}/{second}: could not quarantine', output)
        self.assertEqual((self.bundle / EXE).read_bytes(), original_exe)
        self.assertEqual(self.receipt.read_bytes(), self.old_receipt)
        saved, = self.quarantine.glob(f'*/{BACKUP}')
        self.assertEqual(saved.read_bytes(), b'first move')
        self.assertFalse((self.bundle / BACKUP).exists())
        self.assertEqual((self.bundle / second).read_bytes(), b'failed move')
        shim.unlink()
        self.install('--live')
        self.assert_bundle(self.new)
        self.assertEqual(list(self.quarantine.glob(f'*/{BACKUP}')), [saved])
        self.assertEqual(saved.read_bytes(), b'first move')
        retried, = self.quarantine.glob(f'*/{second}')
        self.assertEqual(retried.read_bytes(), b'failed move')

    def test_invalid_seal_keeps_prior_receipt_then_a_corrected_stage_retries(self):
        invalid = self.rig.tmp / 'invalid' / self.new.name
        shutil.copytree(self.new, invalid)
        fixtures.write(invalid / 'Contents/Resources/gpu.bin', b'modified after signing')
        stage_bundle(self.rig, invalid)
        fixtures.write(self.bundle / BACKUP, b'keep through seal failure')
        status, output = self.rig.run('--live')
        self.assertEqual(status, 1, output)
        self.assertIn('bundle seal verification failed; prior receipt kept', output)
        self.assertEqual(self.receipt.read_bytes(), self.old_receipt)
        self.assertTrue(self.rig.root(STATE + '/pending.tsv').is_file())
        saved, = self.quarantine.glob(f'*/{BACKUP}')
        self.assertEqual(saved.read_bytes(), b'keep through seal failure')

        new_receipt = stage_bundle(self.rig, self.new)
        self.install('--live')
        self.assert_bundle(self.new)
        self.assertEqual(self.receipt.read_bytes(), new_receipt)
        self.assertFalse(self.rig.root(STATE + '/pending.tsv').exists())
        self.assertEqual(list(self.quarantine.glob(f'*/{BACKUP}')), [saved])


if __name__ == '__main__':
    unittest.main(verbosity=2)
