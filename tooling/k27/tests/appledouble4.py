#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""FS1 host regression. Run directly or pass --baseline DIR for full board replay."""
import argparse
import errno
from pathlib import Path
import unittest

from appledouble4_config import projection
from appledouble4_image import (CUSTOM, FINDER, FORK, TAG, directory_entry, fingerprint,
                                read_sidecar, reopen, samples, sidecar, write_image)

BASELINE = None
REMOVABLE = ('FAT', 'exFAT')


class MetadataTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.selected, dump = projection(BASELINE)
        cls.macros = set(dump.splitlines())
        cls.enabled = '#define CONFIG_APPLEDOUBLE 1' in cls.macros
        cls.records = dict(samples())
        cls.expected = {k: fingerprint(v) for k, v in cls.records.items()}

    def test_adjacent_options(self):
        self.assertTrue({'nullfs', 'namedstreams', 'config_file_leases'} <= self.selected)
        for name in ('VOLFS', 'UNION_MOUNTS', 'ARM_PFZ'):
            self.assertIn(f'#define CONFIG_{name} 1', self.macros)

    def check_round_trip(self, fs, enabled):
        image, errors = write_image(fs, self.records, enabled)
        actual = reopen(fs, image)
        self.assertEqual(actual.keys(), self.expected.keys())
        observed = {k: fingerprint(v) for k, v in actual.items()}
        counts = [sum(observed[k][i] == digests[i] for k, digests in self.expected.items())
                  for i in range(5)]
        self.assertEqual(counts, [10] * 5, f'{fs} data/fork/FinderInfo/custom/tags; errors={len(errors)}')
        self.assertFalse(errors)

    def test_daily_fat(self):
        self.check_round_trip('FAT', self.enabled)

    def test_daily_exfat(self):
        self.check_round_trip('exFAT', self.enabled)

    def test_native_attributes(self):
        for enabled in (False, True):
            self.check_round_trip('APFS', enabled)

    def test_without_fallback(self):
        for fs in REMOVABLE:
            image, errors = write_image(fs, self.records, False)
            self.assertEqual(errors, dict.fromkeys(self.records, errno.ENOTSUP))
            self.assertEqual(reopen(fs, image), {k: (v[0], {}) for k, v in self.records.items()})
            plain = {'FS00.BIN': (b'plain', {})}
            image, errors = write_image(fs, plain, False)
            self.assertFalse(errors)
            self.assertEqual(reopen(fs, image), plain)

    def test_missing_sidecar_only_affects_its_sibling(self):
        for fs in REMOVABLE:
            image, _ = write_image(fs, self.records, True)
            # Two clusters per pair starting at 2. Re-encode the name including
            # the VFAT split fields or the exFAT checksum.
            cluster = 2 + 5 * 2 + 1
            size = len(sidecar(self.records['FS05.BIN'][1]))
            orphan = image.replace(directory_entry(fs, '._FS05.BIN', cluster, size),
                                   directory_entry(fs, '._FS99.BIN', cluster, size))
            expected = dict(self.records)
            expected['FS05.BIN'] = (expected['FS05.BIN'][0], {})
            self.assertEqual(reopen(fs, orphan), expected)

    def test_each_stream_matters(self):
        # Alter persisted bytes. A preserved data hash cannot mask a damaged fork or tag.
        data, attrs = self.records['FS09.BIN']
        for fs in REMOVABLE:
            image, _ = write_image(fs, self.records, True)
            for i, value in enumerate((data, attrs[FORK], attrs[FINDER], attrs[CUSTOM], attrs[TAG])):
                with self.subTest(fs=fs, stream=i):
                    pos = image.index(value)
                    changed = image[:pos] + bytes([image[pos] ^ 1]) + image[pos + 1:]
                    result = fingerprint(reopen(fs, changed)['FS09.BIN'])
                    self.assertEqual([j for j in range(5) if result[j] != self.expected['FS09.BIN'][j]], [i])

    def test_optional_attribute_and_truncated_fork(self):
        _, attrs = self.records['FS00.BIN']
        more = {**attrs, 'org.example.extra': b'optional'}
        raw = sidecar(more)
        self.assertEqual(read_sidecar(raw), more)
        with self.assertRaisesRegex(ValueError, 'truncated'):
            read_sidecar(raw[:-1])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', type=Path)
    args, rest = parser.parse_known_args()
    BASELINE = args.baseline
    unittest.main(argv=[__file__, *rest])
