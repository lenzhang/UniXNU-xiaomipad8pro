#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The UEFI's recipe on a synthetic FD: the same image comes back from its own bytes and the published files, a vendor module that is not
published is refused, and so is anything that changed on the way."""
import json
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
import uefi_recipe as recipe  # noqa: E402


def noise(seed, size):
    return random.Random(seed).randbytes(size)


VENDOR = {'piano-uefi': {'uefi/Binaries/Vendor/VendorDxe.efi': noise(1, 60000), 'uefi/Binaries/Panel.xml': b'<Panel>' + noise(2, 9000)},
          'Device-Binaries': {'dodge/Other.efi': noise(3, 30000), 'dodge/Unused.efi': noise(4, 5000)},
          'Mu-Silicium': {'Silicon/Silicium/SiliciumPkg/Applications/UFP/ufp.efi': noise(5, 8000)}}


def module(name, body):
    title = name.encode('utf-16-le') + b'\0\0'
    sections = struct.pack('<I', len(title) + 4 | 0x15 << 24) + title
    sections += bytes(-len(sections) % 4)
    sections += struct.pack('<I', len(body) + 4 | 0x10 << 24) + body
    size = 24 + len(sections)
    data = uuid.uuid5(uuid.NAMESPACE_DNS, name).bytes_le + b'\0\0\x07\0' + size.to_bytes(3, 'little') + b'\xf8' + sections
    return data + b'\xff' * (-len(data) % 8)


def firmware(encoder, modules):
    """An image with a compressed firmware volume of MODULES, {name: body}, between bytes of its own."""
    header = bytearray(72)
    header[40:44] = b'_FVH'
    struct.pack_into('<H', header, 48, len(header))
    plain = bytes(header) + b''.join(module(*item) for item in modules.items()) + b'\xff' * 4096
    packed = recipe.encode(plain, encoder)
    size = 24 + len(packed)
    return b'SHIM' * 999 + size.to_bytes(3, 'little') + b'\2' + recipe.LZMA + struct.pack('<HH', 24, 1) + packed + b'\xffTAIL' * 99


def checkouts(folder):
    """VENDOR's files as the checkouts of uefi_recipe.SOURCES."""
    for source, files in VENDOR.items():
        for name, data in files.items():
            path = folder / source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
    return {name: folder / name for name in VENDOR}


def modules():
    dxe = bytearray(VENDOR['piano-uefi']['uefi/Binaries/Vendor/VendorDxe.efi'])
    dxe[30000:30008] = b'PATCHED!'   # what the build changes in a vendor module
    return {'UniXNU': noise(9, 20000), 'VendorDxe': bytes(dxe), 'Panel': VENDOR['piano-uefi']['uefi/Binaries/Panel.xml'],
            'Other': VENDOR['Device-Binaries']['dodge/Other.efi']}


class Recipe(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.folder = Path(folder.name)
        cls.encoder, cls.sources = recipe.compile_encoder(cls.folder), checkouts(cls.folder / 'sources')
        cls.image = firmware(cls.encoder, modules())

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.output = Path(folder.name)

    def test_the_image_comes_back_without_a_vendor_byte_in_the_release(self):
        made = recipe.write(self.output, self.image, self.sources, self.encoder)
        own = (self.output / recipe.OWN).read_bytes()
        for files in VENDOR.values():
            for data in files.values():
                self.assertFalse([at for at in range(0, len(data) - 64, 64) if data[at:at + 64] in own])
        self.assertEqual([Path(row['path']).name for row in made['files']], ['Panel.xml', 'VendorDxe.efi', 'Other.efi'])
        self.assertIn(b'PATCHED!', own)
        self.assertEqual(recipe.rebuild(made, own, recipe.local(made, self.sources), self.encoder), self.image)
        self.assertEqual(recipe.problems(self.output), [])

    def test_a_vendor_module_nobody_published_is_refused(self):
        more = modules()
        more['VendorDxe'] = more['VendorDxe'][:40000] + noise(77, 20000)
        with self.assertRaisesRegex(ValueError, 'VendorDxe'):
            recipe.make(firmware(self.encoder, more), self.sources)

    def test_what_changed_on_the_way_is_refused(self):
        made = recipe.write(self.output, self.image, self.sources, self.encoder)
        own, files = (self.output / recipe.OWN).read_bytes(), recipe.local(made, self.sources)
        with self.assertRaisesRegex(ValueError, 'VendorDxe.efi is not'):
            recipe.rebuild(made, own, [files[0], files[1][:-1] + b'x', files[2]], self.encoder)
        with self.assertRaisesRegex(ValueError, 'uefi.own.bin is not'):
            recipe.rebuild(made, own + b'x', files, self.encoder)
        (self.output / recipe.RECIPE).write_text(json.dumps(dict(made, sources=dict(made['sources'], **{'piano-uefi': 'https://example.invalid'}))))
        self.assertIn('other sources', recipe.problems(self.output)[0])
        (self.output / recipe.OWN).write_bytes(self.image)
        self.assertIn('holds the compressed volume', recipe.problems(self.output)[-1])

    def test_the_command_line(self):
        image, tool = self.output / 'uefi.img', Path(recipe.__file__)
        image.write_bytes(self.image)
        for step, source, target in (('make', image, self.output / 'made'), ('restore', self.output / 'made', self.output / 'again')):
            subprocess.run([sys.executable, '-B', tool, step, source, target, '--sources', self.folder / 'sources'], check=True, capture_output=True)
        self.assertEqual((self.output / 'again').read_bytes(), self.image)

    def test_tablet_touch_firmware_stripped_and_restored(self):
        from unittest import mock
        tablet_dir = self.output / 'tablet'
        tablet_dir.mkdir()
        fw_name = recipe.TOUCH_FIRMWARE[0]
        fw_bytes = noise(42, 8192)
        (tablet_dir / fw_name).write_bytes(fw_bytes)
        mods = dict(modules(), UniXNU=noise(9, 10000) + fw_bytes + noise(10, 4000))
        img = firmware(self.encoder, mods)
        with mock.patch.object(recipe, '_known_digests', return_value={(fw_name, len(fw_bytes), recipe.sha256(fw_bytes))}):
            made = recipe.write(self.output / 'made', img, self.sources, self.encoder, tablet_dir) if (self.output / 'made').mkdir() is None else None
            own = (self.output / 'made' / recipe.OWN).read_bytes()
            self.assertEqual(made['sources'][recipe.TABLET_SOURCE], recipe.TABLET_BASE)
            self.assertIn(fw_name, [row['path'] for row in made['files'] if row['source'] == recipe.TABLET_SOURCE])
            self.assertFalse(any(fw_bytes[at:at + 64] in own for at in range(0, len(fw_bytes) - 64, 64)))
            self.assertEqual(recipe.rebuild(made, own, recipe.local(made, self.sources, tablet_dir), self.encoder), img)
            self.assertEqual(recipe.problems(self.output / 'made'), [])
            # What a later Android has in its place: the volume fits or not, the image keeps its length and every other byte.
            start, end, plain = recipe.volume(img)
            at = plain.index(fw_bytes)
            for other in (None, b'', fw_bytes[:-1], bytes(4096) + fw_bytes[4096:], noise(43, 8192)):
                files = [other if row['source'] == recipe.TABLET_SOURCE else data
                         for row, data in zip(made['files'], recipe.local(made, self.sources, tablet_dir))]
                changed = recipe.rebuild(made, own, files, self.encoder)
                self.assertEqual((len(changed), changed[:start], changed[end:]), (len(img), img[:start], img[end:]))
                there = recipe.volume(changed)[2]
                self.assertIn(there[at:at + 8192], (bytes(8192), other))
                self.assertEqual((there[:at], there[at + 8192:]), (plain[:at], plain[at + 8192:]))
            fits = recipe.rebuild(made, own, [bytes(4096) + fw_bytes[4096:] if row['source'] == recipe.TABLET_SOURCE else data
                                              for row, data in zip(made['files'], recipe.local(made, self.sources, tablet_dir))], self.encoder)
            self.assertIn(fw_bytes[4096:], recipe.volume(fits)[2])


if __name__ == '__main__':
    unittest.main()
