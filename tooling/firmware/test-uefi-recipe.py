#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The UEFI's recipe on a synthetic FD: the same image comes back from its own bytes and the published files, a vendor module that is not
published is refused, and so is anything that changed on the way."""
import json
from pathlib import Path
import random
import struct
import sys
import tempfile
import unittest
from unittest import mock
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
import uefi_recipe as recipe  # noqa: E402


def noise(seed, size):
    return random.Random(seed).randbytes(size)


VENDOR = {'piano-uefi': {'uefi/Binaries/Vendor/VendorDxe.efi': noise(1, 60000), 'uefi/Binaries/Panel.xml': b'<Panel>' + noise(2, 9000)},
          'Device-Binaries': {'dodge/Other.efi': noise(3, 30000), 'dodge/Unused.efi': noise(4, 5000)},
          'Mu-Silicium': {'Silicon/Silicium/SiliciumPkg/Applications/UFP/ufp.efi': noise(5, 8000)}}

TOUCH = {name: noise(40 + at, 8192) for at, name in enumerate(recipe.TOUCH_FIRMWARE)}   # in the place of the vendor's images


def stock(folder):
    """FOLDER with TOUCH, as the build computer has the vendor's touch firmware."""
    folder.mkdir(parents=True)
    for name, data in TOUCH.items():
        (folder / name).write_bytes(data)
    return folder


def pinned():
    """TOUCH's files are firmware/known-sets' while this runs."""
    return mock.patch.object(recipe, '_known_digests', lambda: {(name, len(data), recipe.sha256(data)) for name, data in TOUCH.items()})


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
    return {'UniXNU': noise(9, 20000) + b''.join(TOUCH.values()) + noise(10, 4000), 'VendorDxe': bytes(dxe), 'Panel': VENDOR['piano-uefi']['uefi/Binaries/Panel.xml'],
            'Other': VENDOR['Device-Binaries']['dodge/Other.efi']}


class Recipe(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.folder = Path(folder.name)
        cls.encoder, cls.sources = recipe.compile_encoder(cls.folder), checkouts(cls.folder / 'sources')
        cls.image, cls.stock = firmware(cls.encoder, modules()), stock(cls.folder / 'stock')

    def setUp(self):
        known = pinned()
        known.start()
        self.addCleanup(known.stop)
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.output = Path(folder.name)

    def test_the_image_comes_back_without_a_vendor_byte_in_the_release(self):
        made = recipe.write(self.output, self.image, self.sources, self.encoder, self.stock)
        own = (self.output / recipe.OWN).read_bytes()
        for files in (*VENDOR.values(), TOUCH):
            for data in files.values():
                self.assertFalse([at for at in range(0, len(data) - 64, 64) if data[at:at + 64] in own])
        self.assertEqual([Path(row['path']).name for row in made['files']], ['Panel.xml', 'VendorDxe.efi', 'Other.efi', *TOUCH])
        self.assertIn(b'PATCHED!', own)
        self.assertEqual(recipe.rebuild(made, own, recipe.local(made, self.sources, self.stock), self.encoder), self.image)
        self.assertEqual(recipe.problems(self.output), [])

    def test_a_vendor_module_nobody_published_is_refused(self):
        more = modules()
        more['VendorDxe'] = more['VendorDxe'][:40000] + noise(77, 20000)
        with self.assertRaisesRegex(ValueError, 'VendorDxe'):
            recipe.make(firmware(self.encoder, more), self.sources, self.stock)

    def test_what_changed_on_the_way_is_refused(self):
        made = recipe.write(self.output, self.image, self.sources, self.encoder, self.stock)
        own, files = (self.output / recipe.OWN).read_bytes(), recipe.local(made, self.sources, self.stock)
        with self.assertRaisesRegex(ValueError, 'VendorDxe.efi is not'):
            recipe.rebuild(made, own, [files[0], files[1][:-1] + b'x', *files[2:]], self.encoder)
        with self.assertRaisesRegex(ValueError, 'uefi.own.bin is not'):
            recipe.rebuild(made, own + b'x', files, self.encoder)
        (self.output / recipe.RECIPE).write_text(json.dumps(dict(made, sources=dict(made['sources'], **{'piano-uefi': 'https://example.invalid'}))))
        self.assertIn('other sources', recipe.problems(self.output)[0])
        (self.output / recipe.OWN).write_bytes(self.image)
        self.assertIn('holds the compressed volume', recipe.problems(self.output)[-1])

    def test_the_vendors_touch_firmware_never_goes_into_a_release(self):
        """No folder, half a folder, another file, or an FD built with another one: no recipe, and nothing written."""
        half, other = stock(self.output / 'half'), stock(self.output / 'other')
        (half / recipe.TOUCH_FIRMWARE[1]).unlink()
        (other / recipe.TOUCH_FIRMWARE[0]).write_bytes(noise(77, 8192))
        made = self.output / 'made'
        made.mkdir()
        for folder, why in ((None, 'none given'), (self.output / 'gone', 'no folder with'), (half, 'lacks ' + recipe.TOUCH_FIRMWARE[1]), (other, 'known-sets')):
            with self.assertRaisesRegex(ValueError, why):
                recipe.write(made, self.image, self.sources, self.encoder, folder)
        name = recipe.TOUCH_FIRMWARE[0]
        for changed in (noise(78, 8192), TOUCH[name][:4000] + b'!' + TOUCH[name][4001:]):
            foreign = dict(modules(), UniXNU=modules()['UniXNU'].replace(TOUCH[name], changed))
            with self.assertRaisesRegex(ValueError, 'uefi.own.bin would hold.*' + name):
                recipe.write(made, firmware(self.encoder, foreign), self.sources, self.encoder, self.stock)
        self.assertEqual(list(made.iterdir()), [])
        # Nor from a recipe that was made before this: a release's check refuses it.
        good = recipe.write(made, self.image, self.sources, self.encoder, self.stock)
        self.assertEqual(recipe.problems(made), [])
        (made / recipe.RECIPE).write_text(json.dumps(dict(good, files=[row for row in good['files'] if row['path'] != name])))
        self.assertIn('touch firmware', recipe.problems(made)[-1])

    def test_the_command_line(self):
        image = self.output / 'uefi.img'
        image.write_bytes(self.image)
        for step, source, target in (('make', image, self.output / 'made'), ('restore', self.output / 'made', self.output / 'again')):
            with mock.patch.object(sys, 'argv', ['uefi_recipe.py', step, str(source), str(target), '--sources', str(self.folder / 'sources'),
                                                 '--tablet', str(self.stock)]), mock.patch('builtins.print'):
                recipe.main()
        self.assertEqual((self.output / 'again').read_bytes(), self.image)

    def test_an_android_with_other_touch_firmware(self):
        """What a later Android has in its place: the volume fits or not, the image keeps its length and every other byte."""
        made = recipe.write(self.output, self.image, self.sources, self.encoder, self.stock)
        own, files = (self.output / recipe.OWN).read_bytes(), recipe.local(made, self.sources, self.stock)
        start, end, plain = recipe.volume(self.image)
        name, row = recipe.TOUCH_FIRMWARE[0], [row['path'] for row in made['files']].index(recipe.TOUCH_FIRMWARE[0])
        at = plain.index(TOUCH[name])

        def rebuilt(other):
            changed = recipe.rebuild(made, own, [*files[:row], other, *files[row + 1:]], self.encoder)
            self.assertEqual((len(changed), changed[:start], changed[end:]), (len(self.image), self.image[:start], self.image[end:]))
            there = recipe.volume(changed)[2]
            self.assertEqual((there[:at], there[at + 8192:]), (plain[:at], plain[at + 8192:]))
            return there[at:at + 8192]
        fits = bytes(4096) + TOUCH[name][4096:]
        for other in (None, b'', TOUCH[name][:-1], noise(43, 8192)):
            self.assertIn(rebuilt(other), (bytes(8192), other))
        self.assertEqual(rebuilt(fits), fits)


if __name__ == '__main__':
    unittest.main()
