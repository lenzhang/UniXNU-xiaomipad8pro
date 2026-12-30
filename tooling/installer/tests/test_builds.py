# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Every official HyperOS there is data for, and one that does not exist yet, passes the complete device check and installs (W-421).

Installer 1.3.1 refused each HyperOS 4 here: "Android has not finished a system update". A new HyperOS goes into the list with
hyperos_builds.py add, before a user has it."""
from contextlib import contextmanager
from pathlib import Path
import unittest
from unittest import mock

import disks
import hyperos_builds
from tablet_files import Case, Release, Shell, assembly, tablet
import stock_firmware

BUILDS = hyperos_builds.official()
FUTURE = 'a later HyperOS'
ALL = {**BUILDS, FUTURE: hyperos_builds.future(BUILDS)}
ELF = b'\x7fELF'
GPU = ('gen80000_gmu.bin', 'gen80000_sqe.fw', 'gen80000_aqe.fw', 'gen80000_zap.mbn')


class Builds(Case):
    def stock_tablet(self, build, verification=True):
        t = self.tablet()
        hyperos_builds.write(t.root / 'dev/disk/by-partlabel', build, ALL[build], t.triplet['vendor_boot_a'], verification,
                             absent=('later_ext',))
        t.slots = tablet.slots.report(Shell(t))
        return t

    def android(self, build):
        """stock_firmware.stock() of BUILD's Android: files of its own that no known set has. The later one keeps only the GPU's in
        their places."""
        files = {row['path']: (ELF if row['name'].endswith('.mbn') else b'') + f'{build} {row["name"]} '.encode() * 9
                 for one in stock_firmware.sets() for row in one['files']
                 if row.get('path') and (build != FUTURE or row['name'] in GPU)}

        class Reader:
            def read(self, row):
                return files.get(row['path'])

        @contextmanager
        def stock(shell):
            yield Reader()
        return stock

    def allowed(self, build, layout, verification=True, change=None):
        t = self.stock_tablet(build, verification)
        if change:
            change(t)
        app = self.app(t, 'install', layout)
        if hasattr(assembly, 'check_firmware'):   # the release's own, on this Android's files
            app.assembly_module['check_firmware'] = assembly.check_firmware
        with mock.patch.object(assembly.stock_firmware, 'stock', self.android(build)):
            app.run()
        self.assertTrue(t.boot().startswith(b'hook'))
        self.assertEqual(t.data('userdata').exists() and 'macos_data' in t.parts, True)
        return t

    def test_the_list_has_every_build_there_is_data_for(self):
        self.assertEqual(len(BUILDS), 13)
        self.assertEqual({build[:3] for build in BUILDS}, {'OS3', 'OS4'})
        self.assertEqual({build[-4:-2] for build in BUILDS}, {'CN', 'EU', 'ID', 'MI', 'TR', 'TW'})
        for build, images in BUILDS.items():
            one_block = [row[0] for says in images.values() for row in says['trees'] if not row[3]]
            self.assertEqual(one_block, ['mi_product'] if build.startswith('OS4') else [], build)

    def test_every_official_build_installs(self):
        for build in BUILDS:
            with self.subTest(build=build):
                t = self.allowed(build, 'android-macos')
                self.assertIn(' android=a ', t.slots)
                self.assertIn(' whole=a:1,b:0 misfit=a:-,b:EMPTY', t.slots)

    def test_every_official_build_installs_without_verification(self):
        for build in BUILDS:
            with self.subTest(build=build):
                self.assertIn(' android=unknown ', self.allowed(build, 'android-macos', verification=False).slots)

    def test_a_later_build_installs(self):
        for layout in ('android-macos', 'macos'):
            for verification in (True, False):
                with self.subTest(layout=layout, verification=verification):
                    self.assertIn(' android=unknown ', self.allowed(FUTURE, layout, verification).slots)

    def test_a_partition_behind_userdata_that_nobody_knows_installs(self):
        def more(t):
            data = t.parts['userdata']
            cut = data['last'] - (1 << 18)
            disks.Gpt(t.disk).sgdisk('--delete=34', f'--new=34:{data["first"]}:{cut}', f'--typecode=34:{data["kind"]}',
                                     '--change-name=34:userdata', f'--new=35:{cut + 1}:{data["last"]}', '--change-name=35:mi_later data')
            t.table = None
            t.sysfs()
        self.assertNotIn('mi_later data', self.allowed(FUTURE, 'android-macos', change=more).parts)

    def test_the_firmware_of_a_later_build(self):
        """The GPU's files are enough; without one of them nothing is written."""
        board = assembly.tool('tooling/build/board.py')['GROUPS']
        names = [row['file'] for group in board.values() for row in group.get('firmware', [])]
        with self.android(FUTURE)(None) as reader:
            found = stock_firmware.collect(reader, stock_firmware.installed_set(reader), names)
        self.assertEqual(sorted(Path(name).name for name in found), sorted(GPU))
        t = self.stock_tablet(FUTURE)
        t.changes, t.log, before = 0, [], t.parts
        app = self.app(t, 'install', 'android-macos')
        app.assembly_module['check_firmware'] = assembly.check_firmware
        with mock.patch('test_builds.GPU', GPU[1:]), mock.patch.object(assembly.stock_firmware, 'stock', self.android(FUTURE)), \
                self.assertRaisesRegex(ValueError, 'do not hold qcom/gen80000_gmu.bin'):
            app.run()
        self.assertEqual((t.changes, t.log, t.parts, t.data('userdata').read_bytes()), (0, [], before, b'photos'))


if __name__ == '__main__':
    unittest.main()
