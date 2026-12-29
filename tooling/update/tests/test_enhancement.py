# SPDX-License-Identifier: GPL-2.0-or-later
"""Real standalone packer -> macOS CLI and boot installer on a synthetic Data volume."""
import hashlib
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

import fixture  # sets the update module search path
import enhancement
import updater

UPDATE = Path(__file__).resolve().parents[1]
RELEASE = runpy.run_path(str(UPDATE.parent / 'release/test-directmetal-directinfer-packs.py'))
BUNDLE = RELEASE['BUNDLE']
METAL = f'private/var/ngpu/app-library/Frameworks/{BUNDLE}/Contents/MacOS/NativeAdrenoMetal'
EXTRA = f'private/var/ngpu/app-library/Frameworks/{BUNDLE}/Contents/Resources/extra.txt'
EXTRA_ADDON = EXTRA.replace('app-library/Frameworks', 'addons')
INFER = 'usr/local/libexec/piano-aned-helper'


class Standalone(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.base = Path(tmp.name)
        metal, _ = RELEASE['products'](cls.base / 'inputs')
        (metal / 'Contents/Info.plist').write_text(
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
            '<plist version="1.0"><dict>'
            '<key>CFBundleExecutable</key><string>NativeAdrenoMetal</string>'
            '<key>CFBundleIdentifier</key><string>com.unixnu.NativeAdrenoMetal6</string>'
            '<key>CFBundleName</key><string>NativeAdrenoMetal6</string>'
            '<key>CFBundlePackageType</key><string>BNDL</string>'
            '<key>CFBundleVersion</key><string>1</string>'
            '</dict></plist>\n'
        )
        for dylib in ('libpiano_a830_direct.dylib', 'libpiano_a830_compiler.dylib'):
            subprocess.run(['clang', '-arch', 'arm64', '-dynamiclib', '-x', 'c', '-', '-o',
                            metal / 'Contents/MacOS' / dylib],
                           input='const char abi[] = "piano-a830-uc-abi=6";\n', text=True, check=True)
        extra = metal / 'Contents/Resources/extra.txt'
        extra.parent.mkdir(parents=True, exist_ok=True)
        extra.write_text('fixture')
        for version in ('v1', 'v2'):
            if version == 'v2':
                extra.unlink()
            shutil.rmtree(metal / 'Contents/_CodeSignature', ignore_errors=True)
            subprocess.run(['clang', '-arch', 'arm64', '-bundle', '-x', 'c', '-', '-o',
                            metal / 'Contents/MacOS/NativeAdrenoMetal'],
                           input=f'const char abi[] = "piano-a830-uc-abi=6";\nconst char ver[] = "ver={version}";\n',
                           text=True, check=True)
            subprocess.run(['/usr/bin/codesign', '-s', '-', '-f', '--deep', metal],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            assert (metal / 'Contents/_CodeSignature/CodeResources').is_file()
            subprocess.run([sys.executable, '-B', RELEASE['PACK'], '--dist', cls.base / version, '--version', version,
                            '--metal', metal], check=True, stdout=subprocess.DEVNULL)

    def version_of(self, path):
        data = Path(path).read_bytes()
        for v in ('v1', 'v2'):
            if f'ver={v}\0'.encode() in data:
                return v
        return None

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=self.base)
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.stage = self.root / 'private/var/piano/userland'
        self.stage.mkdir(parents=True)
        (self.stage / 'manifest.tsv').write_text('# original stage\n')
        (self.stage / 'SHA256SUMS').write_text('OS identity')
        self.dist = self.root / 'dist'
        shutil.copytree(self.base / 'v1', self.dist)
        helpers = self.root / 'usr/local/libexec/piano-update'
        helpers.mkdir(parents=True)
        shutil.copyfile(UPDATE / 'install-pack.sh', helpers / 'install-pack.sh')
        fake = self.root / 'commands'
        fake.mkdir()
        unavailable = 'touch "$PIANO_USERLAND_ROOT/nonstock"; exit 127'
        for name, command in {'python3': unavailable, 'zstd': unavailable, 'codesign': 'exit 0',
                              'id': 'echo 0', 'logger': 'exit 0', 'launchctl': 'exit 1',
                              'sysctl': 'case "$*" in *bootflag*) touch "$PIANO_USERLAND_ROOT/bootflag"; exit 1;; esac\n'
                                        '[ "$*" = "-n machdep.piano_ane_state" ] && printf "version=2\\nready=1\\n"',
                              'ioreg': """echo '"MetalPluginName" = "NativeAdrenoMetal6"'""",
                              'shutdown': 'touch "$PIANO_USERLAND_ROOT/reboot"',
                              'diskutil': 'touch "$PIANO_USERLAND_ROOT/disk" ; exit 1'}.items():
            script = fake / name
            script.write_text('#!/bin/sh\n' + command + '\n')
            script.chmod(0o755)
        self.env = dict(os.environ, PIANO_USERLAND_ROOT=str(self.root), PIANO_USERLAND_NOCHOWN='1',
                        PATH=f'{fake}:/usr/bin:/bin:/usr/sbin:/sbin', PIANO_TEST_NO_REAL_DEVICE='1')

    def install(self, name, *extra, source=None, error=None):
        request = self.root / 'Volumes/Shared/piano-update/request.json'
        previous = request.stat() if request.exists() else None
        result = subprocess.run(['sh', UPDATE / 'piano-update.sh', 'install', '--pack', name, '--from', source or self.dist, *extra],
                                env=self.env, capture_output=True, text=True)
        if error:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn(error, result.stderr)
            self.assertNotIn('Traceback', result.stderr)
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
        if previous:
            self.assertEqual(request.stat().st_ino, previous.st_ino)
            self.assertEqual(request.stat().st_mtime_ns, previous.st_mtime_ns)
        else:
            self.assertFalse(request.exists())
        for forbidden in ('nonstock', 'bootflag', 'reboot', 'disk', 'EFI', 'boot_a'):
            self.assertFalse((self.root / forbidden).exists())
        self.assertFalse(list(self.stage.glob('.pack-*')))
        self.assertEqual((self.stage / 'SHA256SUMS').read_text(), 'OS identity')
        self.assertEqual((self.stage / 'manifest.tsv').read_text(), '# original stage\n')
        return result

    def test_directmetal_updates_independently(self):
        self.install('directmetal')
        self.assertEqual(self.version_of(self.root / METAL), 'v1')
        self.assertEqual(json.loads((self.stage / 'files/directmetal/manifest.json').read_text())['version'], 'v1')
        self.assertFalse((self.root / INFER).exists())
        self.assertFalse((self.root / f'private/var/ngpu/addons/{BUNDLE}/Contents/_CodeSignature').exists())
        self.assertEqual(len(list((self.root / 'usr/local/share/directmetal/metallib').glob('*.metallib'))), 15)
        self.assertTrue((self.root / METAL.replace('app-library/Frameworks', 'addons')).is_symlink())
        manifest = self.base / 'v2/directmetal.manifest.json'
        self.install('directmetal', '--manifest-sha256', hashlib.sha256(manifest.read_bytes()).hexdigest(), source=manifest)
        self.assertEqual(self.version_of(self.root / METAL), 'v2')

    def test_directinfer_pack_is_retired_gracefully(self):
        self.install('directmetal')
        before_packs = (self.stage / 'manifest.packs.tsv').read_bytes()
        log = self.root / 'curl.log'
        self._write_mock_curl({}, log)
        for extra in ((), ('--dry-run',), ('--manifest-sha256', '0' * 64)):
            res = self.install('directinfer', *extra)
            self.assertIn('retired', res.stdout)
            res_remote = self._install_remote('directinfer', *extra)
            self.assertIn('retired', res_remote.stdout)
        self.assertFalse(log.exists())
        self.assertFalse((self.stage / 'files/directinfer').exists())
        self.assertFalse((self.root / INFER).exists())
        self.assertEqual((self.stage / 'manifest.packs.tsv').read_bytes(), before_packs)
        self.assertEqual(self.version_of(self.root / METAL), 'v1')

        with mock.patch.dict(os.environ, self.env), mock.patch.object(updater, 'open_tablet', side_effect=AssertionError):
            for argv in (
                ['updater.py', 'install', '--pack', 'directinfer'],
                ['updater.py', 'install', '--pack', 'directinfer', '--from', str(self.dist), '--dry-run'],
            ):
                buf = io.StringIO()
                with mock.patch.object(sys, 'argv', argv), mock.patch('sys.stdout', buf):
                    updater.main()
                self.assertIn('retired', buf.getvalue())
        self.assertFalse((self.stage / 'files/directinfer').exists())
        self.assertEqual(self.version_of(self.root / METAL), 'v1')

    def test_boot_reinstalls_pack_from_merged_list(self):
        self.install('directmetal')
        (self.root / METAL).unlink()
        result = subprocess.run(['sh', UPDATE.parent / 'userland/install.sh', '--boot'], capture_output=True, text=True,
                                env=dict(self.env, PIANO_USERLAND_STAGE=str(self.stage)))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.version_of(self.root / METAL), 'v1')

    def test_archive_selection_retirement_and_receipt(self):
        self.install('directmetal', source=self.dist / 'directmetal-v1-arm64e.tar.gz')
        extra = self.root / EXTRA
        self.assertTrue(extra.exists())
        receipt = self.root / 'private/var/db/piano-userland/receipt.tsv'
        shutil.copyfile(self.stage / 'manifest.packs.tsv', receipt)
        self.install('directmetal', source=self.base / 'v2')
        self.assertFalse(extra.exists())
        self.assertFalse((self.root / EXTRA_ADDON).exists())
        self.assertEqual(receipt.read_bytes(), (self.stage / 'manifest.packs.tsv').read_bytes())
        self.assertNotIn('Resources/extra.txt', receipt.read_text())

    def test_missing_driver_or_symlink_in_live_path(self):
        (self.root / 'commands/ioreg').write_text('#!/bin/sh\nexit 1\n')
        self.install('directmetal', error='cannot determine running kernel ABI')
        (self.root / 'commands/ioreg').write_text('#!/bin/sh\necho \'"MetalPluginName" = "NativeAdrenoMetal6"\'\n')
        (self.root / 'usr/local/share').mkdir(parents=True, exist_ok=True)
        (self.root / 'usr/local/share/directmetal').symlink_to(self.dist)
        self.install('directmetal', error='symbolic link')
        self.assertFalse((self.dist / 'metallib').exists())
        self.assertFalse((self.root / METAL).exists())

    def test_dry_run_never_opens_maintenance_volumes(self):
        self.install('directmetal', '--dry-run')
        self.assertFalse((self.root / 'private/var/db/piano-userland').exists())
        with mock.patch.dict(os.environ, self.env), mock.patch.object(updater, 'open_tablet', side_effect=AssertionError), \
                mock.patch.object(sys, 'argv', ['updater.py', 'install', '--pack', 'directmetal', '--from', str(self.dist), '--dry-run']):
            updater.main()
        self.assertFalse((self.stage / 'files').exists())

    def test_mismatched_abis_and_unknown_metadata(self):
        file = self.dist / 'directmetal.manifest.json'
        manifest = json.loads(file.read_text())
        manifest['abi_requirements']['a830_user_client'] += 1
        file.write_text(json.dumps(manifest))
        self.install('directmetal', error='kernel ABI mismatch')
        self.assertFalse((self.stage / 'files').exists())
        manifest['abi_requirements']['a830_user_client'] -= 1
        manifest['abi_requirements']['future_note'] = 'ignored'
        manifest['build'] = 'future'
        manifest['files'][0]['description'] = 'ignored'
        file.write_text(json.dumps(manifest))
        self.install('directmetal', '--dry-run')

    def test_digest_failures_preserve_installed_version(self):
        self.install('directmetal', source=self.base / 'v2')
        self.install('directmetal', '--manifest-sha256', '0' * 64, error='manifest SHA-256 mismatch')
        file = self.dist / 'directmetal.manifest.json'
        manifest = json.loads(file.read_text())
        manifest['files'][0]['sha256'] = 'a' * 64
        file.write_text(json.dumps(manifest))
        self.install('directmetal', error='file SHA-256 mismatch')
        (self.dist / 'directmetal-v1-arm64e.tar.gz').write_bytes(b'damaged')
        self.install('directmetal', error='archive SHA-256 mismatch')
        self.assertEqual(self.version_of(self.root / METAL), 'v2')
        self.assertEqual(self.version_of(self.stage / 'files/directmetal' / BUNDLE / 'Contents/MacOS/NativeAdrenoMetal'), 'v2')

    def test_archive_links_duplicates_and_unlisted_files(self):
        file = self.dist / 'directmetal.manifest.json'
        manifest = json.loads(file.read_text())
        path = self.dist / 'directmetal-v1-arm64e.tar.gz'
        original = path.read_bytes()
        # Keep the rest of the real pack intact, with a matching archive digest.
        for kind in ('symlink', 'hardlink', 'duplicate', '../outside', '/outside', 'metallib/extra.metallib'):
            with tarfile.open(fileobj=io.BytesIO(original)) as source, tarfile.open(path, 'w:gz') as tar:
                first, *others = source.getmembers()
                for member in others:
                    tar.addfile(member, source.extractfile(member))
                if kind in ('symlink', 'hardlink'):
                    link = tarfile.TarInfo(first.name)
                    link.type = tarfile.SYMTYPE if kind == 'symlink' else tarfile.LNKTYPE
                    link.linkname = '../outside' if kind == 'symlink' else others[0].name
                    tar.addfile(link)
                else:
                    tar.addfile(first, source.extractfile(first))
                    if kind == 'duplicate':
                        tar.addfile(first, source.extractfile(first))
                    else:
                        tar.addfile(tarfile.TarInfo(kind))
            manifest['pack_sha256'] = hashlib.sha256(path.read_bytes()).hexdigest()
            file.write_text(json.dumps(manifest))
            self.install('directmetal', error='pack member')
        self.assertFalse((self.stage / 'files').exists())

    def test_unsafe_manifest_paths_and_wrong_pack(self):
        file = self.dist / 'directmetal.manifest.json'
        manifest = json.loads(file.read_text())
        wrong = self.dist / 'wrong.manifest.json'
        wrong.write_text(json.dumps({**manifest, 'name': 'directinfer'}))
        self.install('directmetal', source=wrong, error='expected a directmetal manifest')
        wrong.unlink()
        for path in ('metallib/../../outside', '/tmp/escape', 'piano-ane/piano-aned-helper', manifest['files'][1]['path'].upper()):
            manifest['files'][0]['path'] = path
            file.write_text(json.dumps(manifest))
            self.install('directmetal', error='unsafe or duplicate')
        self.assertFalse((self.stage / 'files').exists())

    def test_shell_failed_final_switch_restores_live_files_retirements_receipt_and_stage(self):
        request = self.root / 'Volumes/Shared/piano-update/request.json'
        request.parent.mkdir(parents=True)
        request.write_text('{"action":"previous"}')
        self.install('directmetal')
        merged = self.stage / 'manifest.packs.tsv'
        receipt = self.root / 'private/var/db/piano-userland/receipt.tsv'
        shutil.copyfile(merged, receipt)
        live = self.root / METAL
        retired = self.root / EXTRA
        staged = self.stage / 'files/directmetal' / BUNDLE / 'Contents/MacOS/NativeAdrenoMetal'
        files = (live, retired, merged, receipt, staged, self.stage / 'files/directmetal/manifest.json')
        before = [(p.stat().st_ino, p.read_bytes()) for p in files]
        # Fail only after the new stage and receipt are visible and the old extra file is retired.
        move = self.root / 'commands/mv'
        move.write_text(rf"""#!/bin/sh
case "$*" in
    */manifest.tsv\ */manifest.packs.tsv)
        root=$PIANO_USERLAND_ROOT
        grep -qa 'ver=v2' "$root/{METAL}" &&
        grep -qa 'ver=v2' "$root/private/var/piano/userland/files/directmetal/{BUNDLE}/Contents/MacOS/NativeAdrenoMetal" &&
        test ! -e "$root/{EXTRA}" &&
        ! grep -q Resources/extra.txt "$root/private/var/db/piano-userland/receipt.tsv" &&
        echo 'injected final rename failure' >&2
        exit 1 ;;
esac
exec /bin/mv "$@"
""")
        move.chmod(0o755)
        self.install('directmetal', source=self.base / 'v2', error='injected final rename failure')
        self.assertEqual([(p.stat().st_ino, p.read_bytes()) for p in files], before)

    def test_partial_first_install_leaves_no_new_files(self):
        occupied = self.root / METAL
        occupied.mkdir(parents=True)
        self.install('directmetal', error='occupied pack destination')
        self.assertTrue(occupied.is_dir())
        self.assertFalse((self.root / 'usr/local/share/directmetal').exists())
        self.assertFalse((self.stage / 'files/directmetal').exists())
        self.assertFalse((self.stage / 'manifest.packs.tsv').exists())

    def test_shell_schema_and_selection(self):
        self.install('other', error='expected --pack')
        self.install('directmetal', source=self.dist / 'other.tar.gz', error='different archive')
        file = self.dist / 'directmetal.manifest.json'
        original = json.loads(file.read_bytes())
        for key, value, error in (
                ('version', '..', 'bad pack version'), ('version', 1, 'malformed'),
                ('arch', 'arm64', 'architecture mismatch'), ('archive_format', '../tar.gz', 'archive format'),
                ('abi_requirements', {'a830_user_client': '6'}, 'malformed'),
                ('files', {}, 'malformed'), ('files', original['files'][1:], 'missing'),
                ('files', [dict(original['files'][0], size=True)], 'malformed'),
                ('files', [dict(original['files'][0], path='metallib/vector_add.metallib\n')], 'unsafe'),
                ('files', [*original['files'], dict(original['files'][0], path=original['files'][0]['path'].upper())], 'duplicate')):
            with self.subTest(key=key, error=error):
                file.write_text(json.dumps({**original, key: value}))
                self.install('directmetal', error=error)
        self.assertFalse((self.stage / 'files').exists())

    @unittest.skipUnless(shutil.which('zstd'), 'building a legacy pack requires host zstd')
    def test_legacy_zstd_requires_decoder(self):
        subprocess.run([sys.executable, '-B', RELEASE['PACK'], '--dist', self.dist, '--version', 'legacy',
                        '--metal', self.base / 'inputs' / BUNDLE, '--compression', 'zstd'], check=True, stdout=subprocess.DEVNULL)
        decoder = self.root / 'commands/zstd'
        decoder.unlink()
        self.install('directmetal', error='requires zstd')
        decoder.symlink_to(shutil.which('zstd'))
        self.install('directmetal', source=self.dist / 'directmetal-legacy-arm64e.tar.zst')
        self.assertEqual(self.version_of(self.root / METAL), 'v2')

    def test_shell_matches_python_boot_list_and_preserves_local_edits(self):
        reference = self.root / 'reference'
        stage = reference / 'private/var/piano/userland'
        shutil.copytree(self.stage, stage)
        with mock.patch.dict(os.environ, self.env, PIANO_USERLAND_ROOT=str(reference)):
            updater.install_pack('directmetal', self.dist)
        self.install('directmetal')
        self.assertEqual((stage / 'manifest.packs.tsv').read_bytes(), (self.stage / 'manifest.packs.tsv').read_bytes())
        extra = self.root / EXTRA
        extra.write_text('local change')
        self.install('directmetal', source=self.base / 'v2')
        self.assertEqual(extra.read_text(), 'local change')

    def test_failed_switch_rolls_back_live_and_staged_files(self):
        self.install('directmetal')
        original = (self.stage / 'manifest.packs.tsv').read_bytes()
        replace = os.replace

        def fail_once(source, dest):
            if source.name == 'manifest.tsv':
                raise OSError('injected write failure')
            return replace(source, dest)

        with mock.patch.dict(os.environ, self.env), mock.patch.object(enhancement.os, 'replace', fail_once), \
                self.assertRaisesRegex(OSError, 'injected write failure'):
            updater.install_pack('directmetal', self.base / 'v2')
        self.assertEqual(self.version_of(self.root / METAL), 'v1')
        self.assertEqual((self.stage / 'manifest.packs.tsv').read_bytes(), original)
        self.assertEqual(self.version_of(self.stage / 'files/directmetal' / RELEASE['BUNDLE'] / 'Contents/MacOS/NativeAdrenoMetal'), 'v1')

    def _install_remote(self, name, *extra, env_extra=None, error=None):
        request = self.root / 'Volumes/Shared/piano-update/request.json'
        env = dict(self.env, **(env_extra or {}))
        result = subprocess.run(['sh', UPDATE / 'piano-update.sh', 'install', '--pack', name, *extra],
                                env=env, capture_output=True, text=True)
        if error:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn(error, result.stderr)
            self.assertNotIn('Traceback', result.stderr)
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(request.exists())
        self.assertFalse(list(self.stage.glob('.pack-*')))
        return result

    def _write_mock_curl(self, remote_map, log_file, fail_suffix=None):
        script = self.root / 'commands/curl'
        mapping = '\n'.join(f'    "{url}") cp "{path}" "$out" ;;' for url, path in remote_map.items())
        fail_block = ''
        if fail_suffix:
            fail_block = f'case "$url" in *{fail_suffix}) exit 22 ;; esac\n'
        script.write_text(f"""#!/bin/sh
out='' url='' proto='' redir=''
while [ "$#" -gt 0 ]; do
    case "$1" in
        --proto) proto=$2; shift ;;
        --proto-redir) redir=$2; shift ;;
        -o) out=$2; shift ;;
        https://*|http://*) url=$1 ;;
    esac
    shift
done
printf '%s\\t%s\\t%s\\n' "$proto" "$redir" "$url" >> "{log_file}"
{fail_block}[ "$proto" = "=https" ] && [ "$redir" = "=https" ] || exit 1
case "$url" in
{mapping}
    *) exit 22 ;;
esac
""")
        script.chmod(0o755)

    def test_remote_auto_fetch_urls_and_install(self):
        log = self.root / 'curl.log'
        base = 'https://github.com/lenzhang/DirectMetal/releases/latest/download'
        remote_map = {
            f'{base}/directmetal.manifest.json': self.dist / 'directmetal.manifest.json',
            f'{base}/directmetal-v1-arm64e.tar.gz': self.dist / 'directmetal-v1-arm64e.tar.gz',
        }
        self._write_mock_curl(remote_map, log)
        log.write_text('')
        self._install_remote('directmetal')
        self.assertEqual(self.version_of(self.root / METAL), 'v1')
        lines = log.read_text().splitlines()
        self.assertEqual(lines, [
            f'=https\t=https\t{base}/directmetal.manifest.json',
            f'=https\t=https\t{base}/directmetal-v1-arm64e.tar.gz',
        ])

    def test_remote_rejects_non_https_and_reports_download_failure(self):
        log = self.root / 'curl.log'
        self._write_mock_curl({}, log)
        self._install_remote('directmetal', env_extra={'PIANO_DIRECTMETAL_RELEASE_URL': 'http://example.com/packs'},
                             error='refusing non-HTTPS')
        self._install_remote('directmetal', env_extra={'PIANO_DIRECTMETAL_RELEASE_URL': 'https://'},
                             error='refusing non-HTTPS')
        base = 'https://github.com/lenzhang/DirectMetal/releases/latest/download'
        self._install_remote('directmetal', error='failed to download directmetal manifest')
        self._write_mock_curl({
            f'{base}/directmetal.manifest.json': self.dist / 'directmetal.manifest.json',
            f'{base}/directmetal-v1-arm64e.tar.gz': self.dist / 'directmetal-v1-arm64e.tar.gz',
        }, log, fail_suffix='.tar.gz')
        self._install_remote('directmetal', error='failed to download directmetal archive')
        self.assertFalse((self.root / METAL).exists())

    def test_remote_abi_mismatch_stops_before_archive_download(self):
        log = self.root / 'curl.log'
        base = 'https://github.com/lenzhang/DirectMetal/releases/latest/download'
        bad_manifest = self.root / 'bad-metal.manifest.json'
        meta = json.loads((self.dist / 'directmetal.manifest.json').read_text())
        meta['abi_requirements']['a830_user_client'] += 1
        bad_manifest.write_text(json.dumps(meta))
        self._write_mock_curl({
            f'{base}/directmetal.manifest.json': bad_manifest,
            f'{base}/directmetal-v1-arm64e.tar.gz': self.dist / 'directmetal-v1-arm64e.tar.gz',
        }, log)
        self._install_remote('directmetal', error='kernel ABI mismatch')
        self.assertEqual(log.read_text().splitlines(), [f'=https\t=https\t{base}/directmetal.manifest.json'])
        self.assertFalse((self.root / METAL).exists())

    def test_remote_sha256_mismatch_preserves_installed_pack(self):
        self.install('directmetal', source=self.base / 'v2')
        log = self.root / 'curl.log'
        base = 'https://github.com/lenzhang/DirectMetal/releases/latest/download'
        bad_archive = self.root / 'bad-metal.tar.gz'
        bad_archive.write_bytes(b'corrupted-payload')
        self._write_mock_curl({
            f'{base}/directmetal.manifest.json': self.dist / 'directmetal.manifest.json',
            f'{base}/directmetal-v1-arm64e.tar.gz': bad_archive,
        }, log)
        self._install_remote('directmetal', '--manifest-sha256', '0' * 64, error='manifest SHA-256 mismatch')
        self._install_remote('directmetal', error='archive SHA-256 mismatch')
        self.assertEqual(self.version_of(self.root / METAL), 'v2')
        self.assertEqual(self.version_of(self.stage / 'files/directmetal' / BUNDLE / 'Contents/MacOS/NativeAdrenoMetal'), 'v2')


if __name__ == '__main__':
    unittest.main()
