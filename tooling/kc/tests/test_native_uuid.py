# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A kext UUID identifies the linked image used to decode a log format offset."""
from pathlib import Path
import runpy
import unittest

import contextlib
import io
import json
import sys
import tempfile

here = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(here))
import kc_layout
import kc_native
import kc_prelink
from fileset_kc import Kernelcache, load_commands

fixture = runpy.run_path(str(here / 'tests/test-owned-kc.py'))
linker = runpy.run_path(str(here / 'kc-build.py'))


def image_uuid(bundle='test.driver', message=b'Enable', offset=0, version=b'1.0', target=0, code=0):
    base = kc_layout.BASE
    reserve = kc_native.NativeKext.HEADER_RESERVE
    segments = {name: {'va': base + i * kc_layout.PAGE, 'data': b'', 'sections': []}
                for i, name in enumerate(kc_native.SEGMENTS)}
    text = segments['__TEXT']
    text['data'] = bytes(reserve) + (message + bytes(1)) * 2
    text['sections'] = [('__cstring', base + reserve + offset, len(message) + 1, 2)]
    segments['__TEXT_EXEC']['data'] = bytes([code]) + bytes(7)
    data = segments['__DATA']
    data['data'] = bytes(80) + version.ljust(64, b'\0') + bytes(64)
    sites = [(data['va'] + 180, segments['__TEXT_EXEC']['va'] + target, True, 0xe4fe, False, 0)]
    return kc_prelink.native_uuid(bundle, segments, sites)


class NativeUUID(unittest.TestCase):
    def test_repeat_link(self):
        self.assertEqual(image_uuid(), image_uuid())
        self.assertEqual(len(image_uuid()), 16)

    def test_distinct_images(self):
        original = image_uuid()
        for change in (dict(bundle='other.driver'), dict(message=b'Charge'), dict(offset=7),
                       dict(version=b'1.1'), dict(target=4), dict(code=1)):
            with self.subTest(**change):
                self.assertNotEqual(original, image_uuid(**change))

    def test_linked_object(self):
        # Only synthetic Mach-O records. Exercise both consumers of the linker's UUID.
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            root = Path(tmp)
            obj = root / 'driver.o'
            objects = root / 'objects.json'
            objects.write_text(json.dumps([str(obj)]))
            spec = dict(name='Small', bundle='test.driver', start='_start', stop='_stop',
                        libraries={}, personalities={}, objects=str(objects))

            def simulate(message=b'Enable', code=0, version='1.0', stop='_stop', constant=0):
                data = fixture['native_object'](24, message)
                data[0x404] ^= code  # second instruction, outside the branch relocation
                data[0x420] ^= constant
                obj.write_bytes(data)
                link = linker['CollectionLink'](Kernelcache(fixture['collection']()), fixture['replacement_kernel'](),
                                                [dict(spec, version=version, stop=stop)], [fixture['AMFI']])
                link.link('first-fit', False, None)
                kc = Kernelcache(link.image)
                header = kc.macho(spec['bundle'])['header_at']
                value = next(bytes(kc.data[pos + 8:pos + 24])
                             for cmd, pos, _ in load_commands(kc.data, header) if cmd == 0x1b)
                rows = kc_layout.prelink_info(kc)['_PrelinkInfoDictionary']
                row = next(r for r in rows if r['CFBundleIdentifier'] == spec['bundle'])
                self.assertEqual(row['OSBundleUUID'], value)
                return value

            original = simulate()
            self.assertEqual(original, simulate())
            for change in (dict(message=b'Charge'), dict(code=1), dict(version='1.1'),
                           dict(stop='_start'), dict(constant=1)):
                with self.subTest(**change):
                    self.assertNotEqual(original, simulate(**change))


if __name__ == '__main__':
    unittest.main()
