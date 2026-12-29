#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline fixtures for the standalone image, seed and Metal build inputs."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest

REPO = Path(__file__).resolve().parents[2]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class StandaloneInputs(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='standalone-k27-')
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.env = {key: value for key, value in os.environ.items()
                    if not key.startswith(('K27_', 'K273_', 'PIANO_', 'TURNIP_', 'KC_', 'ADRENO830_'))}
        self.env.update(HOME=tmp.name, PYTHONDONTWRITEBYTECODE='1')

    def command(self, *args, cwd=REPO, **env):
        return subprocess.run(args, cwd=cwd, env=dict(self.env, **env), capture_output=True, text=True, timeout=30)

    def test_seed_round_trip_and_frontends(self):
        packer_dir = REPO / 'tooling/bootimg/darwinboot'
        upstream = (packer_dir / 'UPSTREAM').read_text()
        pin = tomllib.loads((REPO / 'unixnu.lock').read_text())['pin']['DarwinBoot']['commit']
        self.assertIn(pin, upstream)
        self.assertIn(sha(packer_dir / 'packed_ramdisk.py'), upstream)
        sys.path.insert(0, str(packer_dir))
        self.addCleanup(sys.path.pop, 0)
        import packed_ramdisk

        raw, seed = self.work / 'raw.img', self.work / 'seed.img'
        page = packed_ramdisk.PAGE
        raw.write_bytes(b'A' * page + bytes(page) + b'B' * page + bytes(page))
        record = packed_ramdisk.pack(raw, seed)
        self.assertEqual(record['sha256'], sha(raw))
        logical, extents = packed_ramdisk.regions(seed.read_bytes())
        self.assertEqual(logical, 4 * page)
        self.assertEqual([(offset, bytes(data)) for offset, data in extents],
                         [(0, b'A' * page), (2 * page, b'B' * page)])
        with self.assertRaises(ValueError):
            packed_ramdisk.regions(seed.read_bytes() + b'X')
        for name in ('compact-seed.py', 'stage-soft-metal.py', 'stage-boot-run.py'):
            result = self.command(sys.executable, REPO / 'tooling/k27' / name, '--help')
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_systemos_shims_and_manifest_bytes(self):
        shims = REPO / 'tooling/k273/systemos-shims/sbin'
        self.assertEqual(sha(shims / 'fsck'), '306c6ca7407560340797866e077e053627ad409277d1b9da58106fce4cf717cb')
        self.assertEqual(sha(shims / 'mount'), '9147ff097bcbb20ea531b156d5376fe1b48a353a835bbb80d07d3a10ba953ea3')
        self.assertEqual(self.command(shims / 'fsck', '-fy', 'fixture').returncode, 0)
        for phase in ('1', '2'):
            self.assertEqual(self.command(shims / 'mount', '-P', phase).returncode, 0)
        # Redirect the installed absolute mount.real path inside the fixture.
        real, mount = self.work / 'mount.real', self.work / 'mount'
        real.write_text('#!/bin/sh\nprintf "<%s>\\n" "$@"\nexit 17\n')
        real.chmod(0o755)
        mount.write_text((shims / 'mount').read_text().replace('/sbin/mount.real', f'"{real}"'))
        result = self.command('/bin/sh', mount, '-t', 'apfs', 'file with spaces', '/Volumes/Data')
        self.assertEqual(result.returncode, 17)
        self.assertEqual(result.stdout.splitlines(), ['<-t>', '<apfs>', '<file with spaces>', '</Volumes/Data>'])

    def test_pack_pins_are_separate_from_kernel_sources(self):
        feeds = tomllib.loads((REPO / 'feeds.toml').read_text())
        packs = {p['name']: p for p in feeds['pack']}
        self.assertEqual(set(packs), {'directmetal'})
        for name in ('directmetal',):
            self.assertTrue(packs[name]['archive_url'].endswith(f"{name}-{packs[name]['version']}-arm64e.tar.gz"))
            self.assertTrue(packs[name]['manifest_url'].endswith(f'{name}.manifest.json'))
            self.assertNotIn(name, {s['name'] for s in feeds['source']})

    def test_kdk_refuses_unverified_dmg_before_extracting(self):
        dmg, out = self.work / 'fixture.dmg', self.work / 'headers'
        dmg.write_bytes(b'no real disk image')
        result = self.command('bash', REPO / 'tooling/ci/stage-kdk-headers.sh', dmg, '0' * 64, out)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('KDK DMG SHA-256 mismatch', result.stderr)
        self.assertFalse(out.exists())

    def test_k273_image_handoff_without_a_clone(self):
        image = self.work / 'tooling/k273/build-k273-image.sh'
        image.parent.mkdir(parents=True)
        shutil.copyfile(REPO / image.relative_to(self.work), image)
        handoff = self.work / 'tooling/k27/build-native-image.sh'
        handoff.parent.mkdir()
        handoff.write_text('#!/bin/sh\nenv\n')
        kernel, base, vma2 = [self.work / name for name in ('linked.macho', 'mac17j.bin', 'vma2.bin')]
        for p in (kernel, base, vma2):
            p.touch()
        result = self.command('bash', image, K273_KERNEL=str(kernel), K273_KC=str(base), K27_KC=str(vma2), K273_ROOT='k27')
        self.assertEqual(result.returncode, 0, result.stderr)
        env = dict(line.split('=', 1) for line in result.stdout.splitlines())
        self.assertNotIn('PIANO_K27_TREE', env)
        self.assertNotIn('TURNIP_K27_TREE', env)
        self.assertEqual(env['K27_RECIPE_DIR'], str(kernel.parent))
        self.assertEqual(env['KC_BASE'], str(base))
        self.assertEqual(env['IOMFB_ABI_REFERENCE_KC'], str(vma2))
        self.assertEqual(env['KC_LINE'], 'k273')
        self.assertFalse((self.work / 'out/k273/k27-tree').exists())

    def test_ci_build_hands_off_both_recipe_dirs(self):
        repo = self.work
        ci = repo / 'tooling/ci/build-kexts.sh'
        ci.parent.mkdir(parents=True)
        shutil.copyfile(REPO / ci.relative_to(repo), ci)
        for sub, name, line in (('ci', 'k27-kernel.sh', 'k27'), ('k273', 'prepare-k27-tree.sh', 'k273')):
            stage = repo / 'tooling' / sub / name
            stage.parent.mkdir(exist_ok=True)
            stage.write_text(f'#!/bin/bash\nset -eu\nmkdir -p "$K27_BUILD_ROOT/{line}"\n'
                             f'echo {line} > "$K27_BUILD_ROOT/{line}/linked"\n'
                             f'echo "$K27_BUILD_ROOT/{line}/linked"\n')
        descriptors = repo / 'tooling/k27/kext'
        descriptors.mkdir(parents=True)
        (descriptors / 'Fake.json').write_text('{}')
        (descriptors.parent / 'build-native-image.sh').write_text("""#!/bin/bash
set -eu
[ -z "${PIANO_K27_TREE:-}" ] && [ "$PIANO_STOP_AFTER" = kexts ]
[ "$K27_KERNEL" = "$K27_RECIPE_DIR/linked" ]
if [ "$KC_LINE" = k273 ]; then
    [ "$IOMFB_ABI_REFERENCE_KC" = "$K27_KC" ] && [ "$KC_BASE" = "$K273_KC" ]
else
    [ "$KC_BASE" = "$K27_KC" ]
fi
mkdir -p out/native-kexts/Fake
printf '%s\n' "$KC_LINE" >> invocations
printf '%s\n' "$KC_LINE" > out/native-kexts/Fake/Fake.o
""")
        result = self.command('bash', ci, cwd=repo, K27_KC='vma2.bin', K273_KC='mac17j.bin')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((repo / 'invocations').read_text().splitlines(), ['k27', 'k273'])
        products = repo / 'out/ci/out'
        self.assertEqual((products / 'kernel-k27-native.macho').read_text().strip(), 'k27')
        self.assertEqual((products / 'kernel-k273-native.macho').read_text().strip(), 'k273')
        archive = self.command('tar', '-xOzf', products / 'piano-kexts.tar.gz', 'native-kexts/Fake/Fake.o')
        self.assertEqual(archive.stdout.strip(), 'k273')

    def test_apple_base_lifetime_and_cleanup(self):
        helper = self.work / 'tooling/ci/with-kernelcache.sh'
        helper.parent.mkdir(parents=True)
        shutil.copyfile(REPO / helper.relative_to(self.work), helper)
        k273 = self.work / 'tooling/k273'
        k273.mkdir()
        (k273 / 'ipsw-members.py').write_text(
            'import sys\nfrom pathlib import Path\nroot=Path(sys.argv[3])\nroot.mkdir()\n'
            '(root / "kernelcache.release.mac17j").write_text("fixture mac17j")\n')
        (k273 / 'decompress-kernelcache.py').write_text(
            'import sys, shutil\nassert sys.argv[3:] == ["--sha256", "fixture digest"]\nshutil.copyfile(sys.argv[1], sys.argv[2])\n')
        repro = self.work / 'tooling/repro'
        repro.mkdir()
        (repro / 'k27-inputs.py').write_text(
            'import sys\nfrom pathlib import Path\npath=Path(sys.argv[2])\n'
            'path.parent.mkdir(parents=True)\npath.write_text("fixture vma2")\n')
        (repro / 'pins.json').write_text('{"kernelcache": {"sha256": "fixture digest"}}')
        base = self.work / 'temporary-inputs'
        base.mkdir()
        command = ['bash', '-c', '[[ -f "$K27_KC" && -f "$K273_KC" ]] && exit 37']
        result = self.command('bash', helper, '--both', *command, KC_DIR=str(base))
        self.assertEqual(result.returncode, 37, result.stderr)
        self.assertEqual(list(base.iterdir()), [])
        result = self.command('bash', helper, 'bash', '-c', '[[ -z "${K27_KC:-}" && -f "$K273_KC" ]]',
                              KC_DIR=str(base))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(list(base.iterdir()), [])

    def test_root_uses_explicit_seed_and_trust_pins(self):
        seed, trust = self.work / 'seed', self.work / 'trust'
        for p in (seed, trust):
            p.touch()
        builder = REPO / 'tooling/k273/make-root-image.sh'
        env = dict(K273_BASE_TRUST=str(trust), K273_SEED=str(seed))
        result = self.command('bash', builder, self.work, **env)
        self.assertIn('K273_BASE_TRUST SHA-256 mismatch', result.stderr)
        result = self.command('bash', builder, self.work, **env,
                              K273_BASE_TRUST_SHA256=sha(trust), K273_SEED_SHA256='0' * 64)
        self.assertIn('K273_SEED SHA-256 mismatch', result.stderr)
        self.assertFalse((self.work / 'manifest').exists())


if __name__ == '__main__':
    unittest.main()
