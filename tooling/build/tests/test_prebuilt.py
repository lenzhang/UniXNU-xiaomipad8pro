#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/build/test_prebuilt.py.
"""The vendor images a release leaves out, filled in from the user's own files (firmware.py). The archives and their gate:
tooling/release/test-pack-maint-release.py."""
import hashlib
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]


@unittest.skipUnless(sys.platform == 'darwin', 'compiles arm64e objects')
class VendorImagesTest(unittest.TestCase):
    """The images a release leaves out are in the objects the collection is linked from."""
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.firmware = runpy.run_path(str(REPO / 'tooling/build/support/firmware.py'))
        self.images, files = {}, []
        for group in ('touch', 'gpu', 'keyboard'):
            for _, row in self.firmware['rows']([group]):
                path = self.root / 'firmware' / row['file']
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(row['symbol'].encode() * 9)
                data = self.images[row['symbol']] = path.read_bytes()
                files.append({'name': path.name, 'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()})
        self.known = {'id': 'test', 'short_name': 'os3', 'files': files}
        self.firmware['SETS'].update(active_set=lambda: self.known)

    def compile(self, name, text):
        source, built = self.root / name, self.root / (name.partition('.')[0] + '.o')
        source.write_text(text)
        subprocess.run(['clang', '-target', 'arm64e-apple-ios26.0', '-ffreestanding', '-c', source, '-o', built], check=True)
        return built

    def definitions(self, objects):
        """{symbol: its bytes up to the next symbol} over OBJECTS, each with one definition."""
        coalesce = runpy.run_path(str(REPO / 'tooling/k27/coalesce-weak.py'))
        found = {}
        for path in objects:
            data = path.read_bytes()
            sections, at = [], 32
            for _ in range(struct.unpack_from('<I', data, 16)[0]):
                command, size = struct.unpack_from('<II', data, at)
                if command == 0x19:
                    for index in range(struct.unpack_from('<I', data, at + 64)[0]):
                        address, _, offset = struct.unpack_from('<QQI', data, at + 72 + 80 * index + 32)
                        sections.append(offset - address)
                at += size
            for _, name, kind, section, _, value in coalesce['entries'](data):
                if kind & 0x0f == 0x0f:
                    self.assertNotIn(name, found)
                    found[name] = data[sections[section - 1] + value:]
        return found

    def check(self, group, objects):
        found = self.definitions(objects)
        for _, row in self.firmware['rows']([group]):
            image = self.images[row['symbol']]
            self.assertTrue(found[f'_{row["symbol"]}'].startswith(image))
            self.assertEqual(struct.unpack_from('<Q', found[f'_{row["symbol"]}_size'])[0], len(image))
            if row.get('digest'):
                self.assertTrue(found[f'_{row["symbol"]}_sha'].startswith(hashlib.sha256(image).hexdigest().encode() + b'\0'))

    def test_the_touch_and_keyboard_units_are_replaced(self):
        for group, module in (('touch', 'PianoTouch'), ('keyboard', 'PianoKeyboard')):
            with self.subTest(module):
                names = [row['symbol'] for _, row in self.firmware['rows']([group])]
                empty = self.compile(f'{module}Firmware.c', '\n'.join(
                    f'const unsigned long {name} = 0, {name}_size = 0; const char {name}_sha[] = "none";' for name in names))
                driver = self.compile(f'{module}.c', '\n'.join(f'extern const char {name}[]; const char *use_{name} = {name};' for name in names))
                objects = self.firmware['fill_in'](group, module, [driver, empty], self.root, self.root, REPO)
                self.assertEqual(objects, [driver, empty])
                self.check(group, objects)

    def test_the_gpu_s_images_replace_the_driver_s_weak_defaults(self):
        defaults = self.compile('Defaults.cpp', (REPO / 'package/PianoA830/adreno830/NativeAdrenoFirmwareDefaults.cpp').read_text())
        with self.assertRaises(AssertionError):
            self.check('gpu', [defaults])
        objects = self.firmware['fill_in']('gpu', 'PianoA830', [defaults], self.root, self.root, REPO)
        self.check('gpu', objects)

    def test_the_images_are_checked_before_the_build(self):
        problems = self.firmware['problems']
        self.assertEqual(problems(self.root, ['touch', 'gpu', 'keyboard', 'torch']), [])
        row = self.firmware['rows'](['keyboard'])[0][1]
        path = self.root / 'firmware' / row['file']
        path.write_bytes(b'another version')
        self.assertIn('is not in the test firmware set', problems(self.root, ['keyboard'])[0])
        path.unlink()
        self.assertIn('is missing', problems(self.root, ['keyboard'])[0])
        # Another set's zap shader is signed for the unit: its length is what a table can say.
        self.known['short_name'] = 'os4'
        zap = next(row for _, row in self.firmware['rows'](['gpu']) if row.get('unit_signed'))
        path = self.root / 'firmware' / zap['file']
        path.write_bytes(bytes(path.stat().st_size))
        self.assertEqual(problems(self.root, ['gpu']), [])
        path.write_bytes(b'short')
        self.assertEqual(len(problems(self.root, ['gpu'])), 1)
        # Non-ELF zap image outside known sets is refused, while a valid ELF minor-OTA zap and valid >=64 B minor-OTA sqe.fw pass.
        path.write_bytes(b'N' * 128)
        self.assertEqual(len(problems(self.root, ['gpu'])), 1)
        path.write_bytes(b'\x7fELF\x02\x01' + b'Z' * 140)
        sqe = next(row for _, row in self.firmware['rows'](['gpu']) if row['file'].endswith('gen80000_sqe.fw'))
        (self.root / 'firmware' / sqe['file']).write_bytes(b'minor-ota-sqe-microcode-' * 8)
        self.assertEqual(problems(self.root, ['gpu']), [])


if __name__ == '__main__':
    unittest.main()
