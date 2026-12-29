#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The identity of a macOS system and the pinned one (image/macos_release.py)."""
from pathlib import Path
import sys
import unittest

REPO = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO))
from tooling.persist.volumes import macos_release  # noqa: E402

RECORDS = [dict(path='/image/OS/b', cpu=1, subtype=2, filetype=2, hash_type=2, cdhash='11'),
           dict(path='/image/OS/a', cpu=1, subtype=3, filetype=2, hash_type=2, cdhash='22'),
           dict(path='/image/Preboot/a', cpu=1, subtype=2, filetype=6, hash_type=2, cdhash='33')]
TOOL = dict(path='/image/Data/usr/local/bin/tool', cpu=1, subtype=2, filetype=2, hash_type=2, cdhash='44')


class Identity(unittest.TestCase):
    def test_every_program_of_the_system_counts_and_none_of_the_data_volume(self):
        code = macos_release.system_code(RECORDS)
        self.assertEqual(macos_release.system_code([*reversed(RECORDS), TOOL]), code)
        for record in RECORDS:
            with self.subTest(record['path']):
                changed = [dict(r, cdhash='55') if r is record else r for r in RECORDS]
                self.assertNotEqual(macos_release.system_code(changed), code)

    def test_a_system_disk_of_another_macos_is_not_built_unnoticed(self):
        code = macos_release.system_code(RECORDS)
        with self.assertRaisesRegex(ValueError, code):
            macos_release.check_release(RECORDS, {'root_code_sha256': 'other'})
        macos_release.check_release(RECORDS, {'root_code_sha256': code})

    def test_version_names_the_macos(self):
        release = dict(macos='27.3.1 (26C91)')
        record = macos_release.version_record(release, RECORDS, 4096)
        self.assertEqual((record['macos'], record['root_code_sha256']),
                         (release['macos'], macos_release.system_code(RECORDS)))
        self.assertEqual(record['disk_bytes'], 4096)


if __name__ == '__main__':
    unittest.main()
