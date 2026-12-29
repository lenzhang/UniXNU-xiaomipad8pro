#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests for tooling/release/mac-prebuilt.py: status/plan/cut/fetch with stubbed Apple tools.

The stubs stand for xcrun (metal, metallib, clang), llvm-as, security, openssl and codesign so a cut runs in about a
second and the archive bytes are deterministic without rebuilding the GPU bundle. Negative cases cover a changed
.metal input, a wrong hash, path traversal and a missing .metallib."""
import gzip
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CLI = HERE / 'mac-prebuilt.py'
SPEC = importlib.util.spec_from_file_location('mac_prebuilt', CLI)
mac = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(mac)

TEST_TEAM = 'TESTTEAM12'
TEAM = os.environ.setdefault('PIANO_CAMERA_TEAM', TEST_TEAM)
CERT_DER = b'piano-mac-prebuilt-test-cert'
CERT_SHA1 = hashlib.sha1(CERT_DER).hexdigest().upper()
GROUP = TEAM + '.com.unixnu.PianoCamera'
ENTITLEMENTS = {
    'com.unixnu.PianoCamera': {
        'com.apple.developer.system-extension.install': True,
        'com.apple.security.device.camera': True,
        'com.apple.security.application-groups': [GROUP],
    },
    'com.unixnu.PianoCamera.Extension': {
        'com.apple.security.app-sandbox': True,
        'com.apple.security.application-groups': [GROUP],
        'com.apple.security.temporary-exception.iokit-user-client-class': ['PianoCameraUserClient'],
        'com.unixnu.piano-camera.client': True,
    },
    'com.unixnu.PianoCameraCapture': {'com.apple.security.device.camera': True},
}

XCRUN_STUB = '''#!@PY@
import hashlib
import sys
from pathlib import Path
args = sys.argv[1:]
def output():
    return Path(args[args.index('-o') + 1])
if 'metal' in args:
    source = Path(args[args.index('-c') + 1])
    target = output()
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(b'AIR:' + source.read_bytes())
elif 'metallib' in args:
    source = Path(args[args.index('-o') - 1])
    target = output()
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(b'MTLB' + hashlib.sha256(source.read_bytes()).digest())
elif 'clang' in args:
    der = b'der'
    slot = (0xfade7172).to_bytes(4, 'big') + (8 + len(der)).to_bytes(4, 'big') + der
    # A SHA-256 CodeDirectory stub: hash type 2 at byte 37, so package-camera.py reads its CDHash from the bytes.
    code_directory = ((0xfade0c02).to_bytes(4, 'big') + (44).to_bytes(4, 'big') + b'\\0' * 29
                      + bytes([2]) + b'\\0' * 6)
    total = 20 + 8 + len(code_directory) + len(slot)
    superblob = ((0xfade0cc0).to_bytes(4, 'big') + total.to_bytes(4, 'big')
                 + (2).to_bytes(4, 'big') + (0).to_bytes(4, 'big') + (28).to_bytes(4, 'big')
                 + (7).to_bytes(4, 'big') + (28 + len(code_directory)).to_bytes(4, 'big')
                 + code_directory + slot)
    header = (b'\\xcf\\xfa\\xed\\xfe' + (0x0100000c).to_bytes(4, 'little') + b'\\0' * 4
              + (2).to_bytes(4, 'little') + (1).to_bytes(4, 'little') + (16).to_bytes(4, 'little')
              + b'\\0' * 8)
    command = ((0x1d).to_bytes(4, 'little') + (16).to_bytes(4, 'little')
               + (48).to_bytes(4, 'little') + len(superblob).to_bytes(4, 'little'))
    target = output()
    target.write_bytes(header + command + superblob)
else:
    sys.exit('xcrun stub: ' + repr(args))
'''

LLVM_AS_STUB = '''#!@PY@
import sys
from pathlib import Path
args = sys.argv[1:]
source = Path(args[0])
target = Path(args[args.index('-o') + 1])
target.parent.mkdir(parents=True, exist_ok=True)
target.write_bytes(b'AIR:' + source.read_bytes())
'''

SECURITY_STUB = '''#!@PY@
import sys
args = sys.argv[1:]
if args and args[0] == 'find-identity':
    print('  1) @HASH@ "Apple Development: test"')
elif args and args[0] == 'find-certificate':
    print('-----BEGIN CERTIFICATE-----')
    print('AAAA')
    print('-----END CERTIFICATE-----')
'''

OPENSSL_STUB = '''#!@PY@
import sys
args = sys.argv[1:]
if 'x509' in args:
    if '-outform' in args:
        sys.stdout.buffer.write(@DER@)
    else:
        print('subject=CN=Test,OU=@TEAM@')
'''

CODESIGN_STUB = '''#!@PY@
import plistlib
import sys
ENTS = @ENTS@
def ident(bundle):
    name = bundle.rstrip('/').rsplit('/', 1)[-1]
    if name.endswith('.systemextension'):
        return 'com.unixnu.PianoCamera.Extension'
    if name == 'PianoCamera.app':
        return 'com.unixnu.PianoCamera'
    if name == 'PianoCameraCapture.app':
        return 'com.unixnu.PianoCameraCapture'
    return 'unknown'
args = sys.argv[1:]
if '--verify' in args:
    sys.exit(0)
if '-dvvv' in args:
    sys.stderr.write('Identifier=' + ident(args[-1]) + '\\nTeamIdentifier=@TEAM@\\n'
                     + 'CDHash=' + @CDHASH@ + '\\nFormat=app bundle\\nHash type=sha256\\n')
    sys.exit(0)
if '-d' in args and '--entitlements' in args:
    sys.stdout.buffer.write(plistlib.dumps(ENTS[ident(args[-1])]))
    sys.exit(0)
sys.exit(0)
'''


CODE_DIRECTORY = ((0xfade0c02).to_bytes(4, 'big') + (44).to_bytes(4, 'big') + b'\0' * 29
                  + bytes([2]) + b'\0' * 6)
TEST_CDHASH = repr(hashlib.sha256(CODE_DIRECTORY).hexdigest()[:40])


def sha_file(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def make_stubs(root):
    binary = root / 'bin'
    binary.mkdir(parents=True)
    texts = {
        'xcrun': XCRUN_STUB,
        'llvm-as': LLVM_AS_STUB,
        'security': SECURITY_STUB.replace('@HASH@', CERT_SHA1),
        'openssl': OPENSSL_STUB.replace('@DER@', repr(CERT_DER)).replace('@TEAM@', TEAM),
        'codesign': CODESIGN_STUB.replace('@ENTS@', repr(ENTITLEMENTS)).replace('@TEAM@', TEAM).replace('@CDHASH@', TEST_CDHASH),
    }
    for name, text in texts.items():
        path = binary / name
        path.write_text(text.replace('@PY@', sys.executable))
        path.chmod(0o755)
    return binary


def run_cli(*args, env=None):
    return subprocess.run([sys.executable, str(CLI), *map(str, args)], capture_output=True, text=True,
                          env=env, timeout=120)


def required_metallibs():
    return {f'metallib/{name}.metallib': b'MTLB' + name.encode() for name, _, _ in mac.SHADER_TARGETS}


def env_for(stubs, include_zstd, zstd):
    env = dict(os.environ)
    dirs = [str(stubs)]
    if include_zstd and zstd:
        dirs.append(str(Path(zstd).parent))
    if include_zstd:
        dirs.append(env.get('PATH', ''))
    env['PATH'] = os.pathsep.join(dirs)
    return env


def run_cut(tmp, version, only, env, label=''):
    out = tmp / f'out-{version}-{only}{label}'
    pin = tmp / f'pin-{version}-{only}{label}.json'
    args = ['cut', '--version', version, '--out', out, '--pin', pin]
    if only:
        args.append('--only-metallib')
    result = run_cli(*args, env=env)
    if result.returncode:
        raise AssertionError(result.stdout + result.stderr)
    return out, pin


SHARED = {}


def setUpModule():
    tmpdir = tempfile.TemporaryDirectory(prefix='mac-prebuilt-shared-')
    tmp = Path(tmpdir.name)
    stubs = make_stubs(tmp)
    env = env_for(stubs, True, shutil.which('zstd'))
    out, pin = run_cut(tmp, '9.9.9', True, env)
    SHARED.update(tmpdir=tmpdir, tmp=tmp, stubs=stubs, env=env, out=out, pin=pin)


def tearDownModule():
    SHARED['tmpdir'].cleanup()


def write_store(directory, version, files, targets=('metallib',)):
    """A standalone pin + manifest + .tar.gz store for fetch negative/positive tests."""
    directory.mkdir(parents=True, exist_ok=True)
    archive_name = f'piano-mac-prebuilt-{version}.tar.gz'
    manifest_name = f'piano-mac-prebuilt-{version}.manifest.json'
    tar_path = directory / '.store.tar'
    with tarfile.open(tar_path, 'w') as tar:
        for name, data in sorted(files.items()):
            info = tarfile.TarInfo(name)
            info.size = len(data)
            info.mtime = 0
            info.mode = 0o644
            tar.addfile(info, io.BytesIO(data))
    with (directory / archive_name).open('wb') as raw:
        with gzip.GzipFile(filename='', mode='wb', fileobj=raw, mtime=0) as gz:
            gz.write(tar_path.read_bytes())
    tar_path.unlink()
    archive = directory / archive_name
    inputs = {'tooling/metal/direct-a830/kernels/vector_add.metal': '0' * 64}
    record = {
        'format': 1,
        'version': version,
        'targets': list(targets),
        'input_digest': mac.digest_inputs(inputs),
        'inputs': inputs,
        'archive': {'filename': archive_name, 'sha256': sha_file(archive), 'bytes': archive.stat().st_size},
        'members': {name: {'sha256': hashlib.sha256(data).hexdigest(), 'bytes': len(data)}
                    for name, data in files.items()},
    }
    manifest_bytes = (json.dumps(record, indent=2, sort_keys=True) + '\n').encode()
    (directory / manifest_name).write_bytes(manifest_bytes)
    pin = dict(record)
    pin['manifest'] = {'filename': manifest_name, 'sha256': hashlib.sha256(manifest_bytes).hexdigest(),
                       'bytes': len(manifest_bytes)}
    pin_path = directory / 'pin.json'
    pin_path.write_text(json.dumps(pin, indent=2, sort_keys=True) + '\n')
    return pin_path


class MacPrebuilt(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix='mac-prebuilt-test-')
        self.tmp = Path(self._tmp.name)
        self.stubs = make_stubs(self.tmp)
        self.zstd = shutil.which('zstd')
        self.env_zstd = env_for(self.stubs, True, self.zstd)
        self.env_nozstd = {'PATH': str(self.stubs)}

    def tearDown(self):
        self._tmp.cleanup()

    def cut(self, version='9.9.9', only=True, env=None, label=''):
        return run_cut(self.tmp, version, only, env or self.env_zstd, label)

    def test_status_and_plan_skip_on_match_and_are_fast(self):
        out, pin = SHARED['out'], SHARED['pin']
        data = json.loads(pin.read_text())
        self.assertEqual(data['targets'], ['metallib'])
        self.assertEqual(set(data['members']), set(mac.REQUIRED_METALLIBS))
        self.assertIn('tooling/metal/direct-a830/kernels/vector_add.metal', data['inputs'])
        self.assertIn('tooling/camera/extension/package-camera.py', data['inputs'])
        self.assertEqual(list(out.glob('.cut-*')), [])
        self.assertTrue(any(out.glob('piano-mac-prebuilt-9.9.9.tar.*')))
        started = time.monotonic()
        status = run_cli('status', '--pin', pin)
        elapsed = time.monotonic() - started
        self.assertEqual(status.returncode, 0, status.stdout + status.stderr)
        self.assertIn('UP-TO-DATE', status.stdout)
        self.assertLess(elapsed, 2.0)
        plan = run_cli('plan', '--pin', pin)
        self.assertEqual(plan.returncode, 0, plan.stdout + plan.stderr)
        self.assertIn('UP-TO-DATE', plan.stdout)
        self.assertIn('metallib/vector_add.metallib', plan.stdout)
        self.assertIn(data['input_digest'], plan.stdout)

    def test_changed_metal_input_is_stale_until_reverted(self):
        pin = SHARED['pin']
        metal = ROOT / 'tooling/metal/direct-a830/kernels/vector_add.metal'
        original = metal.read_bytes()
        try:
            metal.write_bytes(original + b'\n// mac-prebuilt test change\n')
            stale = run_cli('status', '--pin', pin)
            self.assertEqual(stale.returncode, 1, stale.stdout + stale.stderr)
            self.assertIn('STALE', stale.stdout)
            self.assertIn('vector_add.metal', stale.stdout)
        finally:
            metal.write_bytes(original)
        fresh = run_cli('status', '--pin', pin)
        self.assertEqual(fresh.returncode, 0, fresh.stdout + fresh.stderr)
        self.assertIn('UP-TO-DATE', fresh.stdout)

    def test_cut_is_deterministic_and_falls_back_to_gzip(self):
        first, pin1 = SHARED['out'], SHARED['pin']
        second, pin2 = self.cut(label='-b')
        archive1 = next(first.glob('piano-mac-prebuilt-9.9.9.tar.*'))
        archive2 = next(second.glob('piano-mac-prebuilt-9.9.9.tar.*'))
        self.assertEqual(archive1.read_bytes(), archive2.read_bytes())
        self.assertEqual(pin1.read_bytes(), pin2.read_bytes())
        self.assertEqual(json.loads(pin1.read_text())['archive']['sha256'], sha_file(archive1))
        out3, pin3 = self.cut(version='9.9.8', env=self.env_nozstd, label='-gz')
        data3 = json.loads(pin3.read_text())
        self.assertTrue(data3['archive']['filename'].endswith('.tar.gz'))
        self.assertTrue((out3 / data3['archive']['filename']).is_file())
        dest = self.tmp / 'dest-gz'
        fetched = run_cli('fetch', '--pin', pin3, '--dest', dest, '--local-dir', out3, env=self.env_nozstd)
        self.assertEqual(fetched.returncode, 0, fetched.stdout + fetched.stderr)
        for name, entry in data3['members'].items():
            self.assertEqual(sha_file(dest / name), entry['sha256'])

    def test_cut_full_includes_camera_package_and_fetch_unpacks_it(self):
        out, pin = self.cut(version='1.2.3', only=False)
        data = json.loads(pin.read_text())
        self.assertEqual(data['targets'], ['metallib', 'camera'])
        self.assertIn('camera/cdhashes.json', data['members'])
        self.assertIn('camera/PianoCamera.app/Contents/Info.plist', data['members'])
        self.assertIn('camera/PianoCamera.app/Contents/MacOS/PianoCamera', data['members'])
        self.assertIn('camera/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture', data['members'])
        extension = 'camera/PianoCamera.app/Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension/Contents/MacOS/com.unixnu.PianoCamera.Extension'
        self.assertIn(extension, data['members'])
        dest = self.tmp / 'dest-camera'
        fetched = run_cli('fetch', '--pin', pin, '--dest', dest, '--local-dir', out, env=self.env_zstd)
        self.assertEqual(fetched.returncode, 0, fetched.stdout + fetched.stderr)
        binary = dest / 'camera/PianoCamera.app/Contents/MacOS/PianoCamera'
        self.assertTrue(binary.is_file())
        self.assertTrue(binary.stat().st_mode & 0o111)

    def test_fetch_local_dir_and_base_url(self):
        out, pin = SHARED['out'], SHARED['pin']
        data = json.loads(pin.read_text())
        local = self.tmp / 'dest-local'
        result = run_cli('fetch', '--pin', pin, '--dest', local, '--local-dir', out)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        remote = self.tmp / 'dest-url'
        result = run_cli('fetch', '--pin', pin, '--dest', remote, '--base-url', out.as_uri())
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for name, entry in data['members'].items():
            self.assertEqual(sha_file(local / name), entry['sha256'])
            self.assertEqual(sha_file(remote / name), entry['sha256'])
            self.assertEqual((local / name).read_bytes(), (remote / name).read_bytes())
        self.assertFalse((local / 'camera').exists())

    def test_fetch_refuses_hash_mismatch_and_member_hash_mismatch(self):
        files = required_metallibs()
        store = self.tmp / 'store-hash'
        pin = write_store(store, '1.0.0', files)
        ok = run_cli('fetch', '--pin', pin, '--dest', self.tmp / 'dest-ok', '--local-dir', store)
        self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
        archive = store / json.loads(pin.read_text())['archive']['filename']
        corrupted = bytearray(archive.read_bytes())
        corrupted[0] ^= 0xff
        archive.write_bytes(corrupted)
        bad = run_cli('fetch', '--pin', pin, '--dest', self.tmp / 'dest-bad', '--local-dir', store)
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn('SHA-256', bad.stdout + bad.stderr)
        store2 = self.tmp / 'store-member'
        pin2 = write_store(store2, '1.0.0', files)
        pin_data = json.loads(pin2.read_text())
        manifest_name = pin_data['manifest']['filename']
        manifest = json.loads((store2 / manifest_name).read_text())
        first = sorted(manifest['members'])[0]
        manifest['members'][first]['sha256'] = '0' * 64
        manifest_bytes = (json.dumps(manifest, indent=2, sort_keys=True) + '\n').encode()
        (store2 / manifest_name).write_bytes(manifest_bytes)
        pin_data = {key: value for key, value in manifest.items()}
        pin_data['manifest'] = {'filename': manifest_name, 'sha256': hashlib.sha256(manifest_bytes).hexdigest(),
                                'bytes': len(manifest_bytes)}
        pin2.write_text(json.dumps(pin_data, indent=2, sort_keys=True) + '\n')
        member_bad = run_cli('fetch', '--pin', pin2, '--dest', self.tmp / 'dest-member', '--local-dir', store2)
        self.assertNotEqual(member_bad.returncode, 0)
        self.assertIn('SHA-256 mismatch', member_bad.stdout + member_bad.stderr)

    def test_fetch_refuses_path_traversal(self):
        files = required_metallibs()
        files['../escape.metallib'] = b'MTLB-escape'
        store = self.tmp / 'store-traversal'
        pin = write_store(store, '1.0.0', files)
        dest = self.tmp / 'dest-traversal'
        result = run_cli('fetch', '--pin', pin, '--dest', dest, '--local-dir', store)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('unsafe archive path', result.stdout + result.stderr)
        self.assertFalse((self.tmp / 'escape.metallib').exists())
        self.assertFalse((dest / 'escape.metallib').exists())

    def test_fetch_refuses_missing_metallib(self):
        files = required_metallibs()
        del files['metallib/tiled_mipmaps.metallib']
        store = self.tmp / 'store-missing-lib'
        pin = write_store(store, '1.0.0', files)
        dest = self.tmp / 'dest-missing-lib'
        result = run_cli('fetch', '--pin', pin, '--dest', dest, '--local-dir', store)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('missing .metallib', result.stdout + result.stderr)
        self.assertIn('tiled_mipmaps.metallib', result.stdout + result.stderr)
        self.assertFalse(dest.exists())

    def test_fetch_refuses_member_missing_from_archive(self):
        files = required_metallibs()
        store = self.tmp / 'store-missing-member'
        pin = write_store(store, '1.0.0', files)
        data = json.loads(pin.read_text())
        manifest_name = data['manifest']['filename']
        manifest = json.loads((store / manifest_name).read_text())
        manifest['members']['metallib/extra.metallib'] = {'sha256': '1' * 64, 'bytes': 1}
        manifest_bytes = (json.dumps(manifest, indent=2, sort_keys=True) + '\n').encode()
        (store / manifest_name).write_bytes(manifest_bytes)
        data['members'] = manifest['members']
        data['manifest'] = {'filename': manifest_name, 'sha256': hashlib.sha256(manifest_bytes).hexdigest(),
                            'bytes': len(manifest_bytes)}
        pin.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')
        result = run_cli('fetch', '--pin', pin, '--dest', self.tmp / 'dest-missing-member', '--local-dir', store)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('missing archive members', result.stdout + result.stderr)

    def test_dry_run_runs_no_tools_and_writes_nothing(self):
        out = self.tmp / 'dry-out'
        pin = self.tmp / 'dry-pin.json'
        result = run_cli('cut', '--version', '9.9.9', '--out', out, '--pin', pin, '--only-metallib', '--dry-run',
                         env={'PATH': '', 'LLVM_AS': 'llvm-as'})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('out metallib/tiled_mipmaps.metallib', result.stdout)
        self.assertFalse(out.exists())
        self.assertFalse(pin.exists())

    def test_status_without_pin_is_stale(self):
        result = run_cli('status', '--pin', self.tmp / 'none.json')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('STALE', result.stdout)
        self.assertIn('no-pin', result.stdout)



class InRepo(unittest.TestCase):
    """prebuilt/mac/: the committed files themselves, and copies of them in a small repository."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='mac-prebuilt-in-repo-')
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name)
        for name in mac.SHADER_INPUTS | mac.CAMERA_INPUTS:
            (self.repo / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, self.repo / name)
        shutil.copytree(ROOT / mac.IN_REPO, self.repo / mac.IN_REPO)
        subprocess.run(['git', 'init', '-q', self.repo], check=True,
                       env={k: v for k, v in os.environ.items() if not k.startswith('GIT_')})

    def stale(self):
        return mac.in_repo_stale(mac.vendored(self.repo), self.repo)

    def cut(self):
        """cut --in-repo with the committed files in place of Apple's tools."""
        def iig(repo, names, folder):
            for name in names:
                kept = folder / hashlib.sha256(name.encode()).hexdigest()[:32]
                kept.mkdir(parents=True)
                (kept / 'header').write_bytes(b'// header\n' + (repo / name).read_bytes())
                (kept / 'impl').write_bytes(b'// impl\n')
        with mock.patch.multiple(
                mac, make_iig=iig, tool_versions=lambda: {},
                make_metallibs=lambda work, folder: shutil.copytree(ROOT / mac.IN_REPO / 'metallib', folder, dirs_exist_ok=True),
                make_camera=lambda bundle: shutil.copytree(ROOT / mac.IN_REPO / mac.CAMERA_BUNDLE, bundle)), \
                mock.patch('sys.stdout', io.StringIO()):
            return mac.command_cut_in_repo(self.repo)

    def test_the_committed_folder_is_whole_and_fresh(self):
        result = run_cli('status', '--in-repo')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('UP-TO-DATE', result.stdout)
        members = mac.vendored()['members']
        self.assertEqual({name for name in members if name.startswith('metallib/')}, set(mac.REQUIRED_METALLIBS))
        self.assertIn(f'{mac.CAMERA_BUNDLE}/Contents/MacOS/com.unixnu.PianoCamera.Extension', members)
        self.assertLess(sum(member['bytes'] for member in members.values()), 2 << 20)

    def test_a_changed_shader_is_stale(self):
        self.assertEqual(self.stale(), {})
        name = 'tooling/metal/direct-a830/kernels/vector_add.metal'
        with (self.repo / name).open('a') as stream:
            stream.write('// changed\n')
        self.assertEqual(self.stale(), {'metallib': [name]})

    def test_our_own_iig_file_is_cut_and_a_changed_one_is_stale(self):
        source = self.repo / 'package/Own/Own.iig'
        source.parent.mkdir(parents=True)
        source.write_text('class Own;\n')
        self.assertEqual(self.stale(), {'iig': ['package/Own/Own.iig']})
        self.cut()
        self.assertEqual(self.stale(), {})
        self.assertEqual(sum(name.startswith('iig/') for name in mac.vendored(self.repo)['members']), 2)
        source.write_text('class Own; // changed\n')
        self.assertEqual(self.stale(), {'iig': ['package/Own/Own.iig']})

    def test_apples_iig_file_is_never_cut(self):
        source = self.repo / 'iokit/DriverKit/OSObject.iig'
        source.parent.mkdir(parents=True)
        source.write_text('/*\n * Copyright (c) 2019 Apple Inc. All rights reserved.\n */\nclass OSObject;\n')
        with self.assertRaisesRegex(ValueError, "Apple's source"):
            self.cut()

    def test_a_damaged_missing_or_unlisted_file_is_refused(self):
        folder = self.repo / mac.IN_REPO
        victim = folder / 'metallib/vector_add.metallib'
        original = victim.read_bytes()
        victim.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
        with self.assertRaisesRegex(ValueError, 'vector_add.metallib: SHA-256'):
            mac.vendored(self.repo)
        victim.unlink()
        with self.assertRaisesRegex(ValueError, 'files differ .*vector_add'):
            mac.vendored(self.repo)
        victim.write_bytes(original)
        self.assertEqual(self.stale(), {})
        (folder / 'metallib/extra.air').write_bytes(b'x')
        with self.assertRaisesRegex(ValueError, 'files differ .*extra.air'):
            mac.vendored(self.repo)

    def test_the_command_reports_stale_and_refused(self):
        for change, code, word in ((lambda path: path.write_bytes(b'MTLB'), 2, 'mac-prebuilt: '), (None, 1, 'STALE')):
            path = self.repo / mac.IN_REPO / 'metallib/vector_add.metallib'
            original = path.read_bytes()
            if change:
                change(path)
            else:
                (self.repo / 'tooling/camera/extension/Devices.h').write_text('// changed\n')
            vendored, stale = mac.vendored, mac.in_repo_stale
            out, err = io.StringIO(), io.StringIO()
            with mock.patch.multiple(mac, vendored=lambda: vendored(self.repo), in_repo_stale=lambda m: stale(m, self.repo)), \
                    mock.patch('sys.stdout', out), mock.patch('sys.stderr', err):
                self.assertEqual(mac.main(['status', '--in-repo']), code)
            self.assertIn(word, out.getvalue() + err.getvalue())
            path.write_bytes(original)

    def test_nothing_that_names_a_person_or_is_apples_gets_in(self):
        classes, team = mac.privacy_classes(), mac.team_id()
        lib = (ROOT / mac.IN_REPO / 'metallib/vector_add.metallib').read_bytes()
        name = f'{mac.CAMERA_BUNDLE}/Contents/MacOS/com.unixnu.PianoCamera.Extension'
        program = (ROOT / mac.IN_REPO / name).read_bytes()
        mac.vet('metallib/a.metallib', lib, classes, team)
        mac.vet(name, program, classes, team)
        # A CodeDirectory that is not ad hoc; the flags are its fourth word.
        at = program.index(bytes.fromhex('fade0c02')) + 12
        signed = program[:at] + bytes(4) + program[at + 4:]
        for member, data, why in (
                ('metallib/a.metallib', lib + b'Metal/Users/example/x.metal', 'home or build folder'),
                ('metallib/a.metallib', lib + b'\0' + team + b'\0', 'Team ID'),
                ('metallib/a.metallib', lib + b'Apple Development: x', 'certificate'),
                ('metallib/a.metallib', lib + b'\0someone@' + b'mail.net\0', 'e-mail'),
                ('metallib/a.metallib', program, 'not a metallib'),
                ('iig/0/impl', program, 'does not belong'),
                ('iig/0/header', b'/* @APPLE_OSREFERENCE_LICENSE_HEADER_START@ */', 'Apple copyright'),
                (name, signed, 'not ad hoc'),
                (name, bytes.fromhex('cafebabe') + program, 'not a thin')):
            with self.subTest(why=why), self.assertRaisesRegex(ValueError, why):
                mac.vet(member, data, classes, team)

    def test_the_team_id_comes_from_environment_or_local_config(self):
        with mock.patch.dict(os.environ, {'PIANO_CAMERA_TEAM': 'ENVTEAM123'}, clear=False):
            self.assertEqual(mac.team_id(self.repo), b'ENVTEAM123')
        saved = os.environ.pop('PIANO_CAMERA_TEAM', None)
        try:
            config = self.repo / 'private/camera-team'
            config.parent.mkdir()
            config.write_text('LOCALTEAM1\n')
            with mock.patch.dict(os.environ, {'PIANO_CAMERA_TEAM_FILE': ''}, clear=False):
                self.assertEqual(mac.team_id(self.repo), b'LOCALTEAM1')
        finally:
            if saved is not None:
                os.environ['PIANO_CAMERA_TEAM'] = saved

    def test_the_shader_flags_are_mesons(self):
        for name in ('tooling/metal/direct-a830/meson.build', 'tooling/metal/direct-a830/render/meson.build'):
            text = ' '.join((ROOT / name).read_text().split())
            self.assertIn(', '.join(f"'{flag}'" for flag in mac.METAL_FLAGS), text)


if __name__ == '__main__':
    unittest.main()
