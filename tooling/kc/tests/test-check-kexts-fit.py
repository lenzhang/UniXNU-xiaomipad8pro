#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""check-kexts-fit.py without Apple's collection: a missing input never passes, a refused placement fails with the builder's own
words, and the vendor images a release leaves out are counted."""
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parents[1]
REPO = HERE.parents[1]
CHECK = HERE / 'check-kexts-fit.py'
fit = runpy.run_path(str(CHECK))
linker = runpy.run_path(str(HERE / 'kc-build.py'))
objects = runpy.run_path(str(REPO / 'tooling/build/support/data_object.py'))
SEGMENTS = fit['SEGMENTS']


class Fit(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix='kexts fit ')
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.present = self.root / 'present'
        self.present.write_bytes(b'x')

    def run_check(self, *args, **env):
        clean = {key: value for key, value in os.environ.items() if key not in ('K273_KC', 'K273_INPUTS', 'K27_KERNEL')}
        done = subprocess.run([sys.executable, '-B', str(CHECK), str(self.root), *map(str, args)], capture_output=True, text=True,
                              timeout=30, env={**clean, **env})
        return done.returncode, done.stdout + done.stderr

    def test_missing_inputs(self):
        absent = self.root / 'absent'
        for args, env, words in (((), {'K273_INPUTS': str(absent)}, "Apple's collection is missing"),
                                 (('--base', absent), {}, "Apple's collection is missing"),
                                 (('--base', self.present), {}, 'the kernel is missing'),
                                 (('--base', self.present, '--kernel', self.present), {}, 'lacks ARMPlatformStandIn')):
            with self.subTest(args=args, env=env):
                status, said = self.run_check(*args, **env)
                self.assertEqual(status, 2, said)
                self.assertIn(words, said)
                self.assertNotIn('PASS', said)

    def test_no_room(self):
        """The builder's refusal, as it writes it, is a failure whatever else the log says."""
        placement = linker['NativePlacement']({'__DATA': (0, 0x3000)}, [(0x1000, 0x1800)], 'best-fit')
        with self.assertRaises(linker['LinkError']) as refused:
            placement.reserve('__DATA', 0x1900, 'com.example.Large')
        words = 'com.example.Large: no room for its 0x1900-byte native __DATA (largest gap 0x1800, 0x2800 free in 2 gaps)'
        self.assertEqual(str(refused.exception), words)
        rooms = ''.join(f'native placement (best-fit) {segment}: largest gap 0x10, 0x10 free in 1 gaps\n' for segment in SEGMENTS)
        for log, output in ((f'KC link: {words}\n', ''), ('', f'KC link: {words}\n'), (f'{rooms}KC link: {words}\n', '')):
            for error in (None, OSError('exit 1')):
                self.assertEqual(fit['verdict'](log, output, error), (False, [f'FAIL: {words}']))

    def test_verdict(self):
        room = linker['NativePlacement']({'__DATA': (0, 0x3000)}, [(0x1000, 0x1800)], 'best-fit').room('__DATA')
        rooms = [f'native placement (best-fit) {segment}: {room}\n' for segment in SEGMENTS]
        passed, lines = fit['verdict'](''.join(rooms), '', None)
        self.assertTrue(passed)
        self.assertIn('left in __DATA: largest gap 0x1800, 0x2800 free in 2 gaps', lines)
        for log, error in ((''.join(rooms), OSError('exit 1')), (''.join(rooms[:-1]), None), ('', None)):
            with self.subTest(log=log, error=error):
                passed, lines = fit['verdict'](log, 'other words\n', error)
                self.assertFalse(passed)
                self.assertTrue(lines[-1].startswith('FAIL: '))

    def test_vendor_images(self):
        """A placeholder is replaced by zeros of the known size; a unit that carries its image stays."""
        row = {'module': 'Small', 'unit': 'SmallFirmware', 'file': 'nanosic/piano/MCU_Upgrade.bin', 'symbol': 'image'}
        size = fit['image_size']('MCU_Upgrade.bin')
        unit = self.root / 'SmallFirmware.o'
        for carried, filled in ((0, size), (size - 16, 0)):
            objects['write'](unit, objects['images']([(row, bytes(carried), 'none')]))
            found, total = fit['fill_in']('Small', [unit], self.root, [row, {**row, 'module': 'Other'}])
            self.assertEqual((found, total), ([unit], filled))
            self.assertGreaterEqual(fit['NativeKext'](found).sizes['__DATA_CONST'], carried + filled)
        with self.assertRaises(fit['Missing']):
            fit['image_size']('unknown.bin')

    def test_listing(self):
        """A local build lists absolute paths, which may be gone; the objects checked are those of the directory given."""
        kext = self.root / 'Small'
        (kext / 'linked').mkdir(parents=True)
        for name in ('a.o', 'linked/b.o'):
            (kext / name).write_bytes(b'')
        for names in (['a.o', 'linked/b.o'], ['/elsewhere/Small/a.o', '/elsewhere/Small/linked/b.o']):
            (kext / 'objects.json').write_text(json.dumps(names))
            self.assertEqual(fit['listed'](kext), [kext / 'a.o', kext / 'linked/b.o'])
        (kext / 'objects.json').write_text('["/elsewhere/Small/c.o"]')
        with self.assertRaises(fit['Missing']):
            fit['listed'](kext)


if __name__ == '__main__':
    unittest.main()
