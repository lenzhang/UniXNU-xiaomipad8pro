#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""boot_hook.py around a synthetic Android kernel: the boot version the bootloader compares stays the running one, an image that holds
macOS already gets the new UEFI in the old one's place, and a damaged image is refused with nothing written."""
import importlib.util
import tempfile
import unittest
from pathlib import Path

import boot_hook as hook

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('packs', HERE.parent / 'switch/test-pack-selector.py')
packs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(packs)
VERSION, PATCH = hook.BOOT_VERSION_PROPS


def selector():
    head = bytes(4096) + hook.pack.META_MAGIC + bytes(64) + hook.pack.SEL_TAG + hook.pack.SELECTOR_ARGS
    return head + bytes(-len(head) % 16) + bytes(hook.pack.SELECTOR_STACK + 16)


class BootHook(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.android = self.sealed('android', '2026-02')
        self.selector = self.write('selector', selector())
        self.uefi = self.write('uefi', packs.boot(b'UEFI' * 20000, b''))

    def write(self, name, data):
        (self.folder / name).write_bytes(data)
        return self.folder / name

    def sealed(self, name, patch):
        return self.write(name, packs.with_footer(packs.boot(packs.kernel(1 << 20), b'RAMDISK' * 999),
                                                  {VERSION: '16', PATCH: patch, 'other': name}))

    def test_a_new_uefi_takes_the_place_of_the_old_one(self):
        first = hook.hook_boot_image(self.android, self.selector, self.uefi, self.folder / 'first')
        newer = self.write('newer', packs.boot(b'NEXT' * 20000, b''))
        again = hook.hook_boot_image(first, self.selector, newer, self.folder / 'again')
        self.assertEqual(again.read_bytes(), hook.hook_boot_image(self.android, self.selector, newer, self.folder / 'direct').read_bytes())
        self.assertTrue(hook.is_hooked_with(again.read_bytes(), self.selector, newer))
        self.assertFalse(hook.is_hooked_with(first.read_bytes(), self.selector, newer))

    def test_the_boot_version_is_the_running_ones(self):
        image = hook.hook_boot_image(self.android, self.selector, self.uefi, self.folder / 'boot_a', self.sealed('live', '2026-05'))
        props = hook.parse_avb_footer(image.read_bytes())['props']
        self.assertEqual((props[PATCH], props['other']), ('2026-05', 'android'))

    def test_a_damaged_image_is_refused_and_nothing_is_written(self):
        data = bytearray(self.android.read_bytes())
        data[5000] ^= 1
        for name, bad in (('digest', bytes(data)), ('unsealed', packs.boot(packs.kernel(1 << 20), b'')), ('cut', data[:3000]),
                          ('no image', bytes(9000))):
            with self.subTest(name), self.assertRaises(ValueError):
                hook.hook_boot_image(self.write('bad', bad), self.selector, self.uefi, self.folder / 'boot_a')
            self.assertFalse((self.folder / 'boot_a').exists())
        self.assertEqual([p.name for p in self.folder.glob('.boot-hook.*')], [])


if __name__ == '__main__':
    unittest.main()
