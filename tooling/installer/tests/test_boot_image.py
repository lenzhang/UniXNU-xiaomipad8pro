#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""boot_a as the installer writes it, around a synthetic Android kernel: the selector and UEFI go in and come out again, the boot version the
bootloader compares stays, and the RAM image's fields are where a v2 image has them."""
import hashlib
import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
spec = importlib.util.spec_from_file_location('boot_hook', HERE.parent / 'boot-hook.py')
hook = importlib.util.module_from_spec(spec)
spec.loader.exec_module(hook)
pack = hook.pack
VERSION, PATCH = hook.BOOT_VERSION_PROPS


def kernel(banner=b'Linux version 6.6.77-android15 ', size=64 << 10):
    head = bytearray(b'\x5a' * size)
    head[4096:4096 + len(banner)] = banner
    head[:2] = b'MZ'
    struct.pack_into('<I', head, 4, 0x14000000 | 32)   # b primary_entry
    struct.pack_into('<QQ', head, 16, size + 8192, 0)
    head[56:60] = b'ARMd'
    return bytes(head)


def v4(kernel, ramdisk=b''):
    header = bytearray(pack.PAGE)
    header[:8] = b'ANDROID!'
    struct.pack_into('<4I', header, 8, len(kernel), len(ramdisk), 0x1234, pack.V4_HEADER_SIZE)
    struct.pack_into('<I', header, 40, 4)
    return bytes(header) + b''.join(part + bytes(-len(part) % pack.PAGE) for part in (kernel, ramdisk))


def selector():
    head = bytes(4096) + pack.META_MAGIC + bytes(64) + pack.SEL_TAG + pack.SELECTOR_ARGS
    return head + bytes(-len(head) % 16) + bytes(pack.SELECTOR_STACK + 16)


class BootImage(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.android = self.sealed('android', '2026-02')
        self.selector = self.write('selector', selector())
        self.uefi = self.write('uefi', v4(b'UEFI' * 20000))

    def write(self, name, data):
        (self.folder / name).write_bytes(data)
        return self.folder / name

    def sealed(self, name, patch, **options):
        avb = dict(props={VERSION: '16', PATCH: patch, 'other': name}, rollback_index=7)
        return hook.seal_boot_image(v4(kernel(**options), b'RAMDISK' * 999), avb, self.folder / name)

    def test_what_is_kept_as_the_original_android(self):
        import tablet
        original = tablet.TabletInstaller.original_boot
        self.assertTrue(original(self.android))
        self.assertFalse(original(hook.hook_boot_image(self.android, self.selector, self.uefi, self.folder / 'hooked')))
        # The computer's boot_a that starts macOS alone: BootShim and UEFI behind a Linux Image header (docs/persistent-boot.md).
        self.assertFalse(original(self.sealed('macos-only', '2026-02', banner=b'BootShim')))

    def test_android_comes_back_out_of_a_hooked_image(self):
        image = hook.hook_boot_image(self.android, self.selector, self.uefi, self.folder / 'boot_a')
        data = image.read_bytes()
        self.assertEqual(len(data), pack.BOOT_PARTITION)
        android = hook.read_android(data)
        self.assertEqual(android['kernel'], kernel())
        self.assertEqual(android['ramdisk'], b'RAMDISK' * 999)
        self.assertEqual(hook.inspect_hooked_boot(data)[:80000], b'UEFI' * 20000)
        self.assertIsNone(hook.inspect_hooked_boot(self.android.read_bytes()))
        self.assertEqual((android['avb']['props'][PATCH], android['avb']['rollback_index']), ('2026-02', 7))
        self.assertTrue(hook.is_hooked_with(data, self.selector, self.uefi))
        self.assertFalse(hook.is_hooked_with(data, self.selector, self.write('newer', v4(b'NEXT' * 20000))))

    def test_hooking_a_hooked_image_replaces_the_uefi(self):
        first = hook.hook_boot_image(self.android, self.selector, self.uefi, self.folder / 'first')
        newer = self.write('newer', v4(b'NEXT' * 20000))
        again = hook.hook_boot_image(first, self.selector, newer, self.folder / 'again')
        direct = hook.hook_boot_image(self.android, self.selector, newer, self.folder / 'direct')
        self.assertEqual(again.read_bytes(), direct.read_bytes())

    def test_the_boot_version_is_the_running_ones(self):
        live = self.sealed('live', '2026-05')
        image = hook.hook_boot_image(self.android, self.selector, self.uefi, self.folder / 'boot_a', live)
        props = hook.parse_avb_footer(image.read_bytes())['props']
        self.assertEqual((props[PATCH], props['other']), ('2026-05', 'android'))

    def test_a_damaged_image_is_refused_and_nothing_is_written(self):
        data = bytearray(self.android.read_bytes())
        data[5000] ^= 1
        for name, bad in (('digest', bytes(data)), ('unsealed', v4(kernel())), ('cut', data[:3000]), ('no image', bytes(9000))):
            with self.subTest(name), self.assertRaises(ValueError):
                hook.hook_boot_image(self.write('bad', bad), self.selector, self.uefi, self.folder / 'boot_a')
            self.assertFalse((self.folder / 'boot_a').exists())
        self.assertEqual([p.name for p in self.folder.glob('.boot-hook.*')], [])

    def test_the_ram_image(self):
        data = hook.write_v2_boot(b'K' * 5000, b'R' * 100, b'D' * 4097, b'rdinit=/init', 9, (1, 2, 3, 4))
        self.assertEqual(struct.unpack_from('<10I', data, 8), (5000, 1, 100, 2, 0, 0, 3, 4096, 2, 9))
        self.assertEqual(struct.unpack_from('<IIQ', data, 1644), (1660, 4097, 4))
        self.assertEqual((data[4096:9096], data[12288:12388], data[16384:20481]), (b'K' * 5000, b'R' * 100, b'D' * 4097))
        digest = hashlib.sha1(b''.join(p + struct.pack('<I', len(p)) for p in (b'K' * 5000, b'R' * 100, b'', b'', b'D' * 4097)))
        self.assertEqual(data[576:596], digest.digest())
        with self.assertRaisesRegex(ValueError, '511'):
            hook.write_v2_boot(b'', b'', b'', b'x' * 512, 0, (0, 0, 0, 0))


if __name__ == '__main__':
    unittest.main()
