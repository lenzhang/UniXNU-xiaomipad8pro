#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan/UBSan + arm64e + mtools + /sbin/fsck_msdos test suite for piano-esp-fat."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
SRC = HERE.parent / 'piano-esp-fat.c'
REPO = HERE.parents[3]
MFORMAT = shutil.which('mformat') or '/opt/homebrew/bin/mformat'
MCOPY = shutil.which('mcopy') or '/opt/homebrew/bin/mcopy'
MMD = shutil.which('mmd') or '/opt/homebrew/bin/mmd'
MDIR = shutil.which('mdir') or '/opt/homebrew/bin/mdir'
FSCK_MSDOS = '/sbin/fsck_msdos'


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class PianoEspFatTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._build_tmp = tempfile.TemporaryDirectory(prefix='piano-esp-fat-bin-')
        bdir = Path(cls._build_tmp.name)
        cls.san_bin = bdir / 'piano-esp-fat-san'
        cls.arm64e_bin = bdir / 'piano-esp-fat'

        # 1. Build ASan + UBSan binary
        subprocess.run([
            'xcrun', 'clang', '-std=c11', '-O1', '-g',
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-Wall', '-Wextra', '-Werror',
            str(SRC), '-o', str(cls.san_bin),
        ], check=True)

        # 2. Build arm64e Mach-O binary matching configs/userland.toml
        subprocess.run([
            'xcrun', 'clang', '-arch', 'arm64e', '-mmacosx-version-min=14.0',
            '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
            str(SRC), '-o', str(cls.arm64e_bin),
        ], check=True)
        file_out = subprocess.check_output(['/usr/bin/file', str(cls.arm64e_bin)], text=True)
        assert 'Mach-O 64-bit executable arm64e' in file_out, file_out

    @classmethod
    def tearDownClass(cls):
        cls._build_tmp.cleanup()

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='piano-esp-fat-test-')
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def run_fat(self, *args, check=True, use_arm64e=False):
        exe = self.arm64e_bin if use_arm64e else self.san_bin
        env = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1'}
        res = subprocess.run([str(exe), *map(str, args)], env=env, capture_output=True, text=True)
        if check and res.returncode != 0:
            self.fail(f'piano-esp-fat {args} failed (rc={res.returncode}):\nstdout={res.stdout}\nstderr={res.stderr}')
        return res

    def assert_fsck_clean(self, img: Path):
        res = subprocess.run([FSCK_MSDOS, '-n', str(img)], capture_output=True, text=True)
        out = res.stdout + res.stderr
        self.assertEqual(res.returncode, 0, f'fsck_msdos -n failed on {img.name}:\n{out}')
        for bad in ('?', 'Invalid', 'Cluster chain', 'size', 'mismatch', 'differ', 'Lost', 'Unallocated', 'Truncat'):
            self.assertNotIn(bad, out, f'fsck_msdos -n reported anomaly {bad!r}:\n{out}')
        # Also verify FAT1 == FAT2 byte-for-byte directly from BPB!
        with img.open('rb') as fh:
            bpb = fh.read(4096)
            bps, = struct.unpack_from('<H', bpb, 11)
            reserved, = struct.unpack_from('<H', bpb, 14)
            nfats = bpb[16]
            fatsz, = struct.unpack_from('<I', bpb, 36)
            fat_bytes = fatsz * bps
            fh.seek(reserved * bps)
            fat0 = fh.read(fat_bytes)
            for f in range(1, nfats):
                fh.seek((reserved + f * fatsz) * bps)
                fat_f = fh.read(fat_bytes)
                self.assertEqual(fat0, fat_f, f'FAT0 != FAT{f} on {img.name}')

    def make_fat32_image(self, name: str, sector_bytes: int, spc: int, size_mib: int) -> Path:
        img = self.root / name
        total_bytes = size_mib * 1024 * 1024
        with img.open('wb') as fh:
            fh.truncate(total_bytes)
        size_code = {512: '2', 1024: '3', 2048: '4', 4096: '5'}[sector_bytes]
        total_sectors = total_bytes // sector_bytes
        subprocess.run([
            MFORMAT, '-i', str(img), '-F', '-S', size_code, '-M', str(sector_bytes),
            '-T', str(total_sectors), '-c', str(spc), '-v', 'PIANOESP', '::',
        ], check=True)
        self.assert_fsck_clean(img)
        return img

    def mcopy_read(self, img: Path, rel_path: str) -> bytes:
        dest = self.root / f'mcopy-out-{hashlib.md5(rel_path.encode()).hexdigest()}'
        dest.unlink(missing_ok=True)
        subprocess.run([MCOPY, '-i', str(img), f'::{rel_path}', str(dest)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return dest.read_bytes()

    def _exercise_image(self, img: Path, expected_sector: int, expected_cluster: int):
        # 1. Initial info check (has_unixnu == false)
        info0 = json.loads(self.run_fat('info', img).stdout)
        self.assertEqual(info0['sector_bytes'], expected_sector)
        self.assertEqual(info0['cluster_bytes'], expected_cluster)
        self.assertFalse(info0['has_unixnu'])
        self.assertGreater(info0['free_bytes'], 30 * 1024 * 1024)
        baseline_free = info0['free_bytes']

        self.assertEqual(self.run_fat('exists', img, 'EFI/UniXNU', check=False).returncode, 1)

        # 2. Put files covering:
        #    - uppercase pure 8.3 ("EFI", "VERSION")
        #    - mixed-case ("UniXNU", "Image", "PianoMonitor")
        #    - exact 13-char LFN boundary ("initramfs.img") & 26-char ("a123456789012345678901.bin")
        #    - long hyphenated release names ("userland-update.tar", "piano-prebuilt-setup.tar.zst", "auto-update.json")
        #    - 0-byte empty file ("EFI/UniXNU/Update/empty.marker")
        #    - multi-MiB contiguous payload ("EFI/UniXNU/Cache/installer.img", 9.5 MiB + odd tail)
        #    - 24 dense 64-hex SHA256 UEFI filenames sharing a common prefix (forces SFN hash tail + multi-cluster dir!)
        payloads = {
            'EFI/UniXNU/unixnu.toml': b'version = 1\ndefault = "macos"\n',
            'EFI/UniXNU/Payloads/v-1.2.1-3c182cc8/VERSION': b'1.2.1\n',
            'EFI/UniXNU/Installer/1.2.1-ee24192a/Image': b'arm64-linux-kernel-' * 500,
            'EFI/UniXNU/Installer/1.2.1-ee24192a/initramfs.img': os.urandom(131072 + 333),  # 13-char LFN!
            'EFI/UniXNU/Installer/1.2.1-ee24192a/a123456789012345678901.bin': b'exact-26-char-lfn-boundary\n',
            'EFI/UniXNU/Installer/work/auto-update.json': b'{"mode": "update", "version": "1.2.1"}\n',
            'EFI/UniXNU/Update/1.2.1-f96a60a1/userland-update.tar': os.urandom(65536 + 17),
            'EFI/UniXNU/Update/state.json': b'{"result": {"ok": true, "text": ""}}\n',
            'EFI/UniXNU/Update/empty.marker': b'',
            'EFI/UniXNU/Cache/piano-prebuilt-setup.tar.zst': os.urandom(200000),
            'EFI/UniXNU/Cache/installer.img': os.urandom(6 * 1024 * 1024 + 4097),
        }
        for idx in range(24):
            sha_name = f'e3b0c44298fc1c149afbf4c8996fb924{idx:032x}'
            assert len(sha_name) == 64
            payloads[f'EFI/UniXNU/Cache/uefi/{sha_name}'] = f'uefi-ffs-module-{idx}\n'.encode()

        src_dir = self.root / 'src'
        src_dir.mkdir(exist_ok=True)
        for i, (rel, body) in enumerate(payloads.items()):
            host_f = src_dir / f'f-{i}'
            host_f.write_bytes(body)
            self.run_fat('put', img, host_f, rel)
            # Run fsck_msdos -n after EVERY mutation on the first 12 files and final batch!
            if i < 12 or i == len(payloads) - 1:
                self.assert_fsck_clean(img)

        # Verify info has_unixnu == true
        info1 = json.loads(self.run_fat('info', img).stdout)
        self.assertTrue(info1['has_unixnu'])
        self.assertLess(info1['free_bytes'], baseline_free)

        # 3. Cross-read every single written file with BOTH mtools (mcopy) AND piano-esp-fat get!
        for i, (rel, want) in enumerate(payloads.items()):
            self.assertEqual(self.run_fat('exists', img, rel).returncode, 0)
            got_mtools = self.mcopy_read(img, rel)
            self.assertEqual(got_mtools, want, f'mcopy mismatch on {rel}')
            got_dest = self.root / f'got-{i}'
            self.run_fat('get', img, rel, got_dest)
            self.assertEqual(got_dest.read_bytes(), want, f'get mismatch on {rel}')

        # Verify exact case preservation in mdir listing
        mdir_inst = subprocess.check_output([MDIR, '-b', '-i', str(img), '::EFI/UniXNU/Installer/1.2.1-ee24192a'], text=True)
        self.assertIn('initramfs.img', mdir_inst)
        self.assertIn('Image', mdir_inst)

        # 4. Also write a file via mtools (mmd + mcopy) and read/overwrite it via piano-esp-fat!
        mtools_src = self.root / 'from-mtools.txt'
        mtools_src.write_bytes(b'written-by-mtools-first\n')
        subprocess.run([MCOPY, '-i', str(img), str(mtools_src), '::EFI/UniXNU/Update/mtools-Bridge.json'], check=True)
        self.assert_fsck_clean(img)
        bridge_out = self.root / 'bridge-out.json'
        self.run_fat('get', img, 'EFI/UniXNU/Update/mtools-Bridge.json', bridge_out)
        self.assertEqual(bridge_out.read_bytes(), b'written-by-mtools-first\n')

        # 5. Overwrite tests (grow, shrink, zero-length, and back to non-zero)
        for new_body in (b'overwritten-bigger-' * 4096, b'tiny', b'', b'back-from-empty\n'):
            ov_src = self.root / 'ov.bin'
            ov_src.write_bytes(new_body)
            self.run_fat('put', img, ov_src, 'EFI/UniXNU/Update/state.json')
            self.assert_fsck_clean(img)
            self.assertEqual(self.mcopy_read(img, 'EFI/UniXNU/Update/state.json'), new_body)

        # 6. Extract tests (--if-exists on missing dir, and --exclude on real tree)
        missing_extract = self.root / 'absent-out'
        self.run_fat('extract', '--if-exists', img, 'EFI/UniXNU/DoesNotExist', missing_extract)
        self.assertFalse(missing_extract.exists())

        ext_out = self.root / 'extracted-inst'
        self.run_fat('extract', '--exclude', '*.bin', img, 'EFI/UniXNU/Installer', ext_out, use_arm64e=True)
        self.assertEqual((ext_out / '1.2.1-ee24192a/Image').read_bytes(),
                         payloads['EFI/UniXNU/Installer/1.2.1-ee24192a/Image'])
        self.assertEqual((ext_out / '1.2.1-ee24192a/initramfs.img').read_bytes(),
                         payloads['EFI/UniXNU/Installer/1.2.1-ee24192a/initramfs.img'])
        self.assertFalse((ext_out / '1.2.1-ee24192a/a123456789012345678901.bin').exists())

        # 7. Deletion tests: non-recursive rm on non-empty dir must fail; recursive rm frees entire subtree cleanly
        self.assertNotEqual(self.run_fat('rm', img, 'EFI/UniXNU/Cache', check=False).returncode, 0)
        self.assert_fsck_clean(img)

        # Missing path rm is a clean exit-0 no-op
        self.run_fat('rm', '--recursive', img, 'EFI/UniXNU/NoSuchTree')
        self.assert_fsck_clean(img)

        # --keep: everything in the directory but one entry (whatever its case); no such entry, and the directory goes too
        for rel in ('uefi/' + 'a' * 64, 'uefi/' + 'b' * 64, 'apple/26C91/KernelCache', 'a rather long name of an archive.tar.zst'):
            src = self.root / 'keep-src'
            src.write_bytes(rel.encode() * 300)
            self.run_fat('put', img, src, 'EFI/UniXNU/Kept/' + rel)
        free = json.loads(self.run_fat('info', img).stdout)['free_bytes']
        self.assertNotEqual(self.run_fat('rm', '--keep', 'uefi', img, 'EFI/UniXNU/Kept', check=False).returncode, 0)
        self.run_fat('rm', '--recursive', '--keep', 'UEFI', img, 'EFI/UniXNU/Kept')
        self.assert_fsck_clean(img)
        kept_out = self.root / 'kept-out'
        self.run_fat('extract', img, 'EFI/UniXNU/Kept', kept_out)
        self.assertEqual({p.relative_to(kept_out).as_posix() for p in kept_out.rglob('*') if p.is_file()},
                         {'uefi/' + 'a' * 64, 'uefi/' + 'b' * 64})
        self.assertEqual((kept_out / 'uefi' / ('b' * 64)).read_bytes(), ('uefi/' + 'b' * 64).encode() * 300)
        self.assertGreater(json.loads(self.run_fat('info', img).stdout)['free_bytes'], free)
        self.run_fat('rm', '--recursive', '--keep', 'uefi', img, 'EFI/UniXNU/Kept')   # again: nothing to do
        self.run_fat('rm', '--recursive', '--keep', 'absent', img, 'EFI/UniXNU/Kept')
        self.assertEqual(self.run_fat('exists', img, 'EFI/UniXNU/Kept', check=False).returncode, 1)
        self.assert_fsck_clean(img)

        for target in ('EFI/UniXNU/Cache', 'EFI/UniXNU/Update/1.2.1-f96a60a1', 'EFI'):
            self.run_fat('rm', '--recursive', img, target)
            self.assert_fsck_clean(img)
            self.assertEqual(self.run_fat('exists', img, target, check=False).returncode, 1)

        # After removing the entire /EFI tree, 100% of clusters must be returned to free_bytes!
        info_end = json.loads(self.run_fat('info', img).stdout)
        self.assertFalse(info_end['has_unixnu'])
        self.assertEqual(info_end['free_bytes'], baseline_free)

    def test_01_4096_byte_sector_fat32_esp(self):
        # 264 MiB @ 4096-byte sector, spc=1 -> ~67,500 clusters (exact layout.py:mkfs_esp 4K geometry!)
        img4k = self.make_fat32_image('esp-4096-spc1.img', sector_bytes=4096, spc=1, size_mib=264)
        self._exercise_image(img4k, expected_sector=4096, expected_cluster=4096)

    def test_02_512_byte_sector_fat32_esp(self):
        # 64 MiB @ 512-byte sector, spc=1 -> ~129,000 clusters
        img512 = self.make_fat32_image('esp-512-spc1.img', sector_bytes=512, spc=1, size_mib=64)
        self._exercise_image(img512, expected_sector=512, expected_cluster=512)

    def test_04_a_power_cut_leaves_the_old_or_the_new_contents(self):
        # The running macOS replaces the boot menu (piano-update island). Stop at every write in turn: the name always leads to one whole file.
        shim = self.root / 'cut.h'
        shim.write_text('''#include <stdlib.h>
#include <unistd.h>
static inline ssize_t cut_pwrite(int fd, const void *buf, size_t n, off_t off) {
    static int done;
    if (done++ == atoi(getenv("CUT"))) _exit(99);
    return pwrite(fd, buf, n, off);
}
#define pwrite cut_pwrite
''')
        cut_bin = self.root / 'cut'
        subprocess.run(['xcrun', 'clang', '-std=c11', '-D_DARWIN_C_SOURCE', '-include', str(shim), str(SRC), '-o', str(cut_bin)], check=True)
        img = self.make_fat32_image('esp-cut.img', sector_bytes=4096, spc=1, size_mib=264)
        menu = 'EFI/UniXNU/unixnu.toml'
        old, new, src = b'old menu\n' * 700, b'new menu with a word more\n' * 700, self.root / 'menu'
        src.write_bytes(old)
        self.run_fat('put', img, src, menu)
        src.write_bytes(new)
        seen, cut = [], 0
        while True:
            trial = self.root / 'trial.img'
            trial.unlink(missing_ok=True)
            subprocess.run(['cp', '-c', str(img), str(trial)], check=True)
            code = subprocess.run([str(cut_bin), 'put', str(trial), str(src), menu], env={**os.environ, 'CUT': str(cut)}).returncode
            self.assertIn(code, (0, 99))
            seen.append(self.mcopy_read(trial, menu))
            self.assertIn(seen[-1], (old, new), f'after {cut} writes')
            if code == 0:
                break
            cut += 1
        self.assertGreaterEqual(cut, 5)
        self.assertEqual((seen[0], seen[-1]), (old, new))
        self.assertEqual(seen, sorted(seen, key=(old, new).index), 'once new, always new')
        self.assert_fsck_clean(trial)

    def test_05_writers_wait_for_each_other(self):
        img = self.make_fat32_image('esp-many.img', sector_bytes=4096, spc=1, size_mib=264)
        src = self.root / 'many'
        src.write_bytes(os.urandom(50000))
        self.run_fat('put', img, src, 'EFI/UniXNU/first')
        running = [subprocess.Popen([str(self.san_bin), 'put', str(img), str(src), f'EFI/UniXNU/file {n}'],
                                    env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}) for n in range(12)]
        self.assertEqual([p.wait() for p in running], [0] * 12)
        self.assert_fsck_clean(img)
        for n in range(12):
            self.assertEqual(self.mcopy_read(img, f'EFI/UniXNU/file {n}'), src.read_bytes())

    def test_03_userland_toml_plan_includes_piano_esp_fat(self):
        plan = subprocess.run(
            ['python3', str(REPO / 'tooling/userland/stage.py'), '--plan'],
            cwd=str(REPO), capture_output=True, text=True, check=True,
        )
        self.assertIn('/usr/local/libexec/piano-update/piano-esp-fat', plan.stdout)


if __name__ == '__main__':
    unittest.main()
