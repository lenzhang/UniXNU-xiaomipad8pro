#!/usr/bin/env python3
"""Tests (b) and (c): pre-ESP refusal/revert and the Q4 ABI-plugin step table."""
import importlib.util
import hashlib
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
VERIFY = HERE / 'verify-abi-plugin-pre-esp.py'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


pre_esp = load('verify_abi_plugin_pre_esp', VERIFY)
stager = load('stage_step36p16_for_abi_test', HERE / 'stage-step36p16.py')
stage = load('userland_stage_for_abi_test', ROOT / 'tooling/userland/stage.py')
plugin = pre_esp.plugin_name


def signed_fixture(marker, salt=b''):
    code_directory = bytearray(64)
    struct.pack_into('>II', code_directory, 0, 0xfade0c02, len(code_directory))
    code_directory[37] = 2
    code_directory[40:48] = hashlib.sha256(marker + salt).digest()[:8]
    cdhash = hashlib.sha256(code_directory).digest()[:20]
    superblob = struct.pack('>IIIII', 0xfade0cc0, 20 + len(code_directory), 1, 0, 20) + code_directory
    marker += b'\0'
    header = bytearray(32)
    header[:4] = stage.MACHO
    struct.pack_into('<I', header, 16, 1)
    command = struct.pack('<IIII', 0x1d, 16, 48 + len(marker), len(superblob))
    return bytes(header) + command + marker + superblob, cdhash


def trust_cache(hashes):
    entries = b''.join(h + b'\x02\0\0\0' for h in sorted(hashes))
    module = struct.pack('<I16sI', 2, bytes(16), len(hashes)) + entries
    return struct.pack('<II', 1, 8) + module


def device(kernel_abi, bundles, trusted):
    """Q4's model: IOGPU search order, ABI marker and CDHash trust."""
    name = plugin.name_for(kernel_abi) + '.bundle'
    for directory in ('/Library/GPUBundles', '/System/Library/Extensions'):
        bundle = bundles.get(f'{directory}/{name}')
        if bundle and bundle[0] == kernel_abi and bundle[1] <= trusted:
            return name
    return None


class StepTable(unittest.TestCase):
    def test_q4_transition_rollback_retirement_and_same_abi(self):
        b5, b6 = ('b5-plugin', 'b5-direct'), ('b6-plugin', 'b6-direct')
        t5, t6 = set(b5), set(b5) | set(b6)
        self.assertTrue(set(b5) <= t5)
        self.assertTrue(set(b6) <= t6)
        old_path = '/System/Library/Extensions/NativeAdrenoMetal.bundle'
        new_path = '/System/Library/Extensions/NativeAdrenoMetal6.bundle'
        installed = {old_path: (5, set(b5))}
        pushed = installed | {new_path: (6, set(b6))}
        self.assertEqual(device(5, installed, t5), 'NativeAdrenoMetal.bundle')       # 0 installed
        self.assertEqual(device(5, pushed, t5), 'NativeAdrenoMetal.bundle')          # 1 push
        self.assertEqual(device(5, pushed, t5), 'NativeAdrenoMetal.bundle')          # 1r restart
        self.assertEqual(device(6, pushed, t6), 'NativeAdrenoMetal6.bundle')         # 4 K6 boot
        self.assertEqual(device(5, pushed, t5), 'NativeAdrenoMetal.bundle')          # 5 rollback
        self.assertIsNone(device(5, {new_path: (6, set(b6))}, t5))                  # B5 removed too early
        self.assertEqual(device(6, {new_path: (6, set(b6))}, t6), 'NativeAdrenoMetal6.bundle')
        newer = {'b6-plugin-new', 'b6-direct-new'}
        replaced = {new_path: (6, newer)}
        self.assertIsNone(device(6, replaced, t6))                                  # push-then-ESP restart
        self.assertEqual(device(6, replaced, t6 | newer), 'NativeAdrenoMetal6.bundle')  # trust-first

    def test_previous_unit_is_kept_until_explicit_retirement(self):
        self.assertEqual((stager.BUNDLE, stager.GPU_UNIT), ('NativeAdrenoMetal6.bundle', 'gpu-nativeadrenometal6'))
        def row(unit, dest):
            return [unit, 'file', '1', '0644', 'root', 'wheel', '0' * 64, 'files/' + unit + '/x', dest, '-']
        old = row('gpu-nativeadrenometal', '/private/var/ngpu/addons/NativeAdrenoMetal.bundle/Contents/Info.plist')
        other = row('piano-top', '/usr/local/bin/piano-top')
        current = row('gpu-nativeadrenometal6', '/private/var/ngpu/addons/NativeAdrenoMetal6.bundle/Contents/Info.plist')
        base = '/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle'
        links = '/private/var/ngpu/app-library/FrameworksInOS/'
        old_link, link = row('gpu-nativeadrenometal', links + 'NativeAdrenoMetal.bundle'), row('gpu-nativeadrenometal6', links + 'NativeAdrenoMetal6.bundle')
        kept = stager.carried_without_current_gpu([old, old_link, other, current, link], base)
        self.assertEqual(kept, [old, old_link, other])
        bench = row('piano-direct-metal', '/usr/local/libexec/piano-direct-metal/dm-130')
        kept_tip = stager.carried_without_current_gpu([old, other, current, bench], base,
                                                      replace_stager_owned=True)
        self.assertEqual(kept_tip, [old, other])
        for unit, name in (('gpu-nativeadrenometal', 'NativeAdrenoMetal'),
                           ('gpu-nativeadrenometal6', 'NativeAdrenoMetal6')):
            rows = stage.gpu_app2_layer(unit, name, [('Contents/Info.plist', b'plist'),
                                                     ('Contents/MacOS/NativeAdrenoMetal', stage.MACHO + b'piano-a830-uc-abi=6')])
            self.assertTrue(any(f['dest'].startswith('/private/var/ngpu/app-library/Frameworks/') for f, _ in rows))
            self.assertTrue(any(f['dest'].startswith('/private/var/ngpu/addons/') for f, _ in rows))


class PreEsp(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='abi-pre-esp-')
        self.addCleanup(self.tmp.cleanup)
        self.work = Path(self.tmp.name)
        self.pad_side = self.work / 'pad-side'
        self.pad_side.mkdir()
        shutil.copy2(VERIFY, self.pad_side / VERIFY.name)
        shutil.copy2(ROOT / 'tooling/k27/plugin-name.py', self.pad_side / 'plugin-name.py')
        self.staging = self.work / 'staging'
        self.root = self.work / 'root'
        self.trust = self.work / 'trust.bin'
        self.kc = self.work / 'KC.bin'
        entry = {'CFBundleIdentifier': 'com.unixnu.driver.PianoA830',
                 'IOKitPersonalities': {'AGXAccelerator': {
                     'MetalPluginName': 'NativeAdrenoMetal6', 'MetalPluginClassName': 'NativeAdrenoMetalDevice'}}}
        self.kc.write_bytes(plistlib.dumps({'_PrelinkInfoDictionary': [entry]}) + b'\0piano-a830-uc-abi=6\0')
        plugin_bytes, plugin_hash = signed_fixture(b'piano-a830-uc-abi=6')
        direct_bytes, direct_hash = signed_fixture(b'piano-a830-uc-abi=6', b'direct')
        self.trust.write_bytes(trust_cache({plugin_hash, direct_hash}))
        self.revert_log = self.work / 'revert.log'
        self.esp_log = self.work / 'esp-write.log'
        self.revert = self.work / 'revert-userland-kit.sh'
        self.revert.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$REVERT_LOG"\n')
        self.revert.chmod(0o755)
        files = [('Contents/Info.plist', b'fixture plist'),
                 ('Contents/MacOS/NativeAdrenoMetal', plugin_bytes),
                 ('Contents/MacOS/libpiano_a830_direct.dylib', direct_bytes),
                 ('Contents/Resources/gpu_bvh.metallib', b'fixture metallib')]
        rows = stage.gpu_app2_layer('gpu-nativeadrenometal6', 'NativeAdrenoMetal6', files)
        seal = 'Contents/_CodeSignature/CodeResources'
        seal_data = b'fixture code resources'
        rows.append((stager.file_row('gpu-nativeadrenometal6',
                                    '/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle/' + seal,
                                    seal, seal_data), seal_data))
        stage.sync_tree(self.staging, stage.staging_tree({}, rows))
        parsed, payloads = stage.read_staging(self.staging)
        for fields in parsed:
            unit, kind, on, mode, user, group, digest, staged, dest, label = fields
            path = self.root / dest.lstrip('/')
            path.parent.mkdir(parents=True, exist_ok=True)
            if kind == 'link':
                path.symlink_to(payloads[staged].decode())
            else:
                path.write_bytes(payloads[staged])
                path.chmod(int(mode, 8))

    def run_check(self):
        env = dict(os.environ, PIANO_USERLAND_NOCHOWN='1', REVERT_LOG=str(self.revert_log))
        return subprocess.run([sys.executable, str(self.pad_side / VERIFY.name), '--staging', str(self.staging), '--kc', str(self.kc),
                               '--trust-cache', str(self.trust), '--root', str(self.root),
                               '--revert', str(self.revert), 'rollback-fixture'],
                              env=env, capture_output=True, text=True, check=False)

    def test_correct_push_passes_without_revert_or_esp_write(self):
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('10 staged rows', result.stdout)
        self.assertFalse(self.revert_log.exists())
        self.assertFalse(self.esp_log.exists())

    def test_altered_bundle_file_reverts_and_refuses_esp(self):
        target = self.root / 'private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle/Contents/Info.plist'
        target.write_bytes(b'altered')
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('sha256 differs', result.stderr)
        self.assertEqual(self.revert_log.read_text().strip(), 'rollback-fixture')
        self.assertFalse(self.esp_log.exists())

    def test_missing_bundle_file_reverts_and_refuses_esp(self):
        target = self.root / 'private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal'
        target.unlink()
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('missing or not a regular file', result.stderr)
        self.assertEqual(self.revert_log.read_text().strip(), 'rollback-fixture')
        self.assertFalse(self.esp_log.exists())

    def test_broken_addon_link_reverts(self):
        target = self.root / 'private/var/ngpu/addons/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal'
        target.unlink()
        target.symlink_to('/System/Library/Extensions/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal')
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('link target differs', result.stderr)
        self.assertEqual(self.revert_log.read_text().strip(), 'rollback-fixture')

    def test_addons_rows_are_required_not_optional(self):
        manifest = self.staging / 'manifest.tsv'
        original = manifest.read_text()
        addons = '/private/var/ngpu/addons/NativeAdrenoMetal6.bundle/Contents/'
        for relative in ('Info.plist', 'MacOS/NativeAdrenoMetal', 'MacOS/libpiano_a830_direct.dylib',
                         'Resources/gpu_bvh.metallib'):
            with self.subTest(relative=relative):
                manifest.write_text(''.join(line for line in original.splitlines(keepends=True)
                                            if addons + relative not in line))
                result = self.run_check()
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn('required staged rows are absent', result.stderr)
                manifest.write_text(original)

    def test_link_into_the_os_cryptex_is_required_and_read(self):
        dest = '/private/var/ngpu/app-library/FrameworksInOS/NativeAdrenoMetal6.bundle'
        target = self.root / dest.lstrip('/')
        target.unlink()
        target.symlink_to('/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/NativeAdrenoMetal6.bundle')
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('link target differs', result.stderr)
        manifest = self.staging / 'manifest.tsv'
        manifest.write_text(''.join(line for line in manifest.read_text().splitlines(keepends=True) if dest not in line))
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('required staged rows are absent', result.stderr)

    def test_shader_library_and_app_seal_are_required(self):
        manifest = self.staging / 'manifest.tsv'
        original = manifest.read_text()
        base = '/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle/Contents/'
        for relative in ('Resources/gpu_bvh.metallib', '_CodeSignature/CodeResources'):
            with self.subTest(relative=relative):
                manifest.write_text(''.join(line for line in original.splitlines(keepends=True)
                                            if base + relative not in line))
                result = self.run_check()
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn('required staged rows are absent', result.stderr)
                manifest.write_text(original)

    def test_addons_on_disk_copy_is_verified(self):
        target = self.root / 'private/var/ngpu/addons/NativeAdrenoMetal6.bundle/Contents/Info.plist'
        target.write_bytes(b'altered addons copy')
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('on-disk sha256 differs', result.stderr)
        self.assertEqual(self.revert_log.read_text().strip(), 'rollback-fixture')


if __name__ == '__main__':
    unittest.main()
