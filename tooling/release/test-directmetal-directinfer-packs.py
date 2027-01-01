#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the packaging fixtures and the pinned release consumers."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import unittest

HERE = Path(__file__).resolve().parent
PACK = HERE / 'pack-enhancement-packs.py'
REPO = HERE.parents[1]
GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
BUNDLE = 'NativeAdrenoMetal6.bundle'
HOME = b'/home/' + b'packbuilder/'


def products(root):
    metal = root / BUNDLE
    infer = root / 'infer'
    for name in ('NativeAdrenoMetal', 'libpiano_a830_direct.dylib', 'libpiano_a830_compiler.dylib'):
        path = metal / 'Contents/MacOS' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'piano-a830-uc-abi=6\0' + name.encode())
    (metal / 'Contents/Info.plist').write_bytes(b'<plist/>')
    for name in ('piano-ane/piano-aned-helper', 'piano-ane/piano-ane-cpu', 'piano-ane/piano-ane-dsp', 'piano-ane/libpiano_npu_skel.so',
                 'fastrpc/libcdsprpc.dylib', 'fastrpc/piano-fastrpc-hello', 'fastrpc/piano-fastrpc-dspqueue',
                 'mlx/settings.json', 'qwen4-infer', 'llama.cpp/hybrid.sh'):
        path = infer / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(name.encode())
        path.chmod(0o755)
    return metal, infer


class Packs(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.dist = self.root / 'dist'
        self.metal, self.infer = products(self.root / 'inputs')

    def pack(self, *args, error=None, env=None):
        result = subprocess.run([sys.executable, '-B', PACK, '--dist', self.dist, '--version', '2.1', *args],
                                capture_output=True, text=True, env=env)
        if error:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
            self.assertFalse(list(self.dist.glob('*')))
        else:
            self.assertEqual(result.returncode, 0, result.stderr)

    def members(self, name, abi):
        meta = json.loads((self.dist / f'{name}.manifest.json').read_text())
        self.assertEqual((meta['name'], meta['version'], meta['arch'], meta['abi_requirements']), (name, '2.1', 'arm64e', abi))
        archive = self.dist / f'{name}-2.1-arm64e.tar.gz'
        self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(), meta['pack_sha256'])
        self.assertEqual(meta['archive_format'], 'tar.gz')
        with tarfile.open(archive, 'r:gz') as tar:
            files = {entry.name: tar.extractfile(entry).read() for entry in tar}
        self.assertEqual(meta['files'], [dict(path=p, size=len(b), sha256=hashlib.sha256(b).hexdigest()) for p, b in sorted(files.items())])
        return files

    def test_independent_reproducible_products(self):
        (self.infer / 'mlx/settings.json').write_bytes(HOME + b'config')
        (self.infer / 'piano-ane/fastrpc_shell_unsigned_3').write_bytes(b'never ship')
        self.pack('--metal', self.metal)
        self.assertEqual(len(list(self.dist.iterdir())), 2)
        metal = self.members('directmetal', {'a830_user_client': 6})
        self.assertEqual({p: b for p, b in metal.items() if p.startswith('metallib/')},
                         {f'metallib/{p.name}': p.read_bytes() for p in (REPO / 'prebuilt/mac/metallib').glob('*.metallib')})
        self.assertIn(f'{BUNDLE}/Contents/MacOS/libpiano_a830_compiler.dylib', metal)
        self.pack('--infer', self.infer)
        infer = self.members('directinfer', {'piano_ane_control': 2})
        self.assertIn('piano-ane/libpiano_npu_skel.so', infer)
        self.assertIn('fastrpc/piano-fastrpc-dspqueue', infer)
        self.assertIn('qwen4-infer/qwen4-infer', infer)
        self.assertIn('llama.cpp/hybrid.sh', infer)
        self.assertNotIn('piano-ane/fastrpc_shell_unsigned_3', infer)
        self.assertEqual(infer['mlx/settings.json'], b'/build'.ljust(len(HOME), b'/') + b'config')
        before = {p: p.read_bytes() for p in self.dist.iterdir()}
        for path in (self.root / 'inputs').rglob('*'):
            os.utime(path, (1, 1))
        self.pack('--metal', self.metal, '--infer', self.infer)
        self.assertEqual(before, {p: p.read_bytes() for p in self.dist.iterdir()})

    def test_guard(self):
        signed = runpy.run_path(str(HERE / 'test-pack-maint-release.py'))['signed']
        for data, failure in ((signed(b'com.apple.tool', 1), 'platform binary'),
                              (b'/boot_images/boot/QcomPkg/Drivers', 'UEFI drivers'),
                              (b'mail test' + b'@' + b'mail.example.dev', 'e-mail address')):
            with self.subTest(failure):
                (self.infer / 'piano-ane/piano-aned-helper').write_bytes(data)
                self.pack('--infer', self.infer, error=failure)

    def test_incomplete_or_wrong_plugin(self):
        compiler = self.metal / 'Contents/MacOS/libpiano_a830_compiler.dylib'
        compiler.write_bytes(b'piano-a830-uc-abi=7')
        self.pack('--metal', self.metal, error='ABI mismatch')
        compiler.unlink()
        self.pack('--metal', self.metal, error=compiler.name)

    def test_only_legacy_build_needs_zstd(self):
        env = {**os.environ, 'PATH': ''}
        self.pack('--infer', self.infer, '--compression', 'zstd', env=env, error='zstd is required')
        self.pack('--infer', self.infer, env=env)
        self.members('directinfer', {'piano_ane_control': 2})

    def test_build_overrides_one_shader(self):
        built = self.root / 'shaders'
        built.mkdir()
        (built / 'vector_add.metallib').write_bytes(b'latest')
        self.pack('--metal', self.metal, '--shaders', built)
        metal = self.members('directmetal', {'a830_user_client': 6})
        self.assertEqual(metal['metallib/vector_add.metallib'], b'latest')
        self.assertIn('metallib/gpu_bvh.metallib', metal)

    def test_do_not_take_dsp_runtime_or_links_in_optional_tools(self):
        stray = self.infer / 'mlx/fastrpc_shell_unsigned_3'
        stray.write_bytes(b'vendor')
        self.pack('--infer', self.infer, error='vendor DSP runtime')
        stray.unlink()
        stray.symlink_to('../qwen4-infer')
        self.pack('--infer', self.infer, error='symlink')

    @unittest.skipUnless(sys.platform == 'darwin' and os.getenv('PIANO_PACKS_DIR'), 'requires cached packs and codesign')
    def test_pipeline_and_release_stager_use_the_same_packs(self):
        out = self.root / 'stage'
        subprocess.run(['bash', 'tooling/pipeline/bundle.sh', out], cwd=REPO, env=GIT_ENV, check=True)
        bench = out / 'piano-direct-metal'
        for folder in (out, bench):
            subprocess.run(['shasum', '-a', '256', '-c', 'SHA256SUMS'], cwd=folder, check=True, stdout=subprocess.DEVNULL)
        stage = runpy.run_path(str(HERE / 'stage-step36p16.py'))
        stage['pinned_metal'](out, bench)
        commit, _, direct = stage['staged_producer'](out)
        self.assertEqual(commit, subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=REPO, env=GIT_ENV, text=True).strip())
        self.assertEqual(direct, stage['digest'](bench / 'libpiano_a830_direct.dylib'))
        plugin = out / 'pure-direct' / stage['BUNDLE']
        stage['verify'](plugin, '--deep')
        for library in bench.glob('*.dylib'):
            self.assertEqual(stage['identity'](library)['architectures'], ['arm64e'])
        (bench / 'libpiano_a830_direct.dylib').write_bytes(b'changed')
        with self.assertRaisesRegex(SystemExit, 'standalone files'):
            stage['pinned_metal'](out, bench)

        rows, tools = stage['pinned_infer'](self.root / 'build')
        dests = {row['dest'] for row, _ in rows}
        self.assertTrue({
            '/usr/local/libexec/piano-aned-helper', '/usr/local/libexec/piano-ane-cpu',
            '/usr/local/libexec/piano-ane-dsp', '/private/var/piano/npu-dsp/libpiano_npu_skel.so',
            '/usr/local/lib/libcdsprpc.dylib', '/usr/local/lib/libcdsprpc.so',
            '/usr/local/libexec/piano-fastrpc/piano-fastrpc-hello',
            '/usr/local/libexec/piano-fastrpc/piano-fastrpc-dspqueue',
            '/usr/local/include/piano-fastrpc/remote.h', '/usr/local/include/piano-fastrpc/remote64.h',
            '/usr/local/include/piano-fastrpc/rpcmem.h', '/usr/local/include/piano-fastrpc/dspqueue.h',
            '/usr/local/include/piano-fastrpc/AEEStdDef.h', '/usr/local/include/piano-fastrpc/AEEStdErr.h',
            '/usr/local/include/piano-fastrpc/fastrpc_import.h',
        }.issubset(dests))
        self.assertEqual(set(tools), {'libcdsprpc.dylib', 'piano-fastrpc-hello', 'piano-fastrpc-dspqueue'})

    @unittest.skipUnless(os.getenv('PIANO_PACKS_DIR'), 'requires cached public release packs')
    def test_release_assets_include_the_guarded_pair(self):
        assets = runpy.run_path(str(REPO / 'tooling/ci/test-release-assets.py'))
        case = assets['ReleaseAssets']()
        self.addCleanup(case.doCleanups)
        case.setUp()
        assets['GIT_ENV']['INCLUDE_ENHANCEMENT_PACKS'] = '1'
        for _ in range(2):  # Re-running the release replaces its previous verified pack outputs.
            result = case.release()
            self.assertEqual(result.returncode, 0, result.stderr)
        expected = {'FD-SHA256.txt', 'install-piano-macos-skill.tar.gz'}
        for pack in tomllib.loads((REPO / 'feeds.toml').read_text())['pack']:
            for key, sha in [('archive_url', 'pack_sha256'), ('manifest_url', 'manifest_sha256')]:
                name = Path(pack[key]).name
                expected.add(name)
                self.assertEqual(hashlib.sha256((case.assets / name).read_bytes()).hexdigest(), pack[sha])
        case.assert_packaged(expected)

    @unittest.skipUnless(os.getenv('PIANO_PACKS_DIR'), 'requires cached public release packs')
    def test_maintenance_setup_opt_in(self):
        built = self.root / 'built'
        runpy.run_path(str(HERE / 'test-pack-maint-release.py'))['Built'](built)
        result = subprocess.run([sys.executable, '-B', HERE / 'pack-maint-release.py', 'setup', '--dist', self.dist,
                                 '--selector', built / 'selector.bin', '--adt', built / 'kernel.adt', '--live', built / 'live',
                                 '--uefi', built / 'uefi.img', '--uefi-sources', built / 'sources', '--enhancement-packs'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual({p.name for p in self.dist.glob('*.manifest.json')}, {'directmetal.manifest.json'})
        self.assertEqual({p.name for p in self.dist.glob('piano-*')}, {'piano-prebuilt-setup.tar.zst', 'piano-prebuilt-userland.tar.zst'})


if __name__ == '__main__':
    unittest.main()
