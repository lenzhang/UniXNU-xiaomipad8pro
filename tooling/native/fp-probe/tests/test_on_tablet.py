#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""on_tablet.py against this repository's own stage-firmware, with a made-up split image instead of a mounted partition."""
from contextlib import contextmanager
import hashlib
import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parents[1]
INSTALLER = HERE.parents[1] / 'installer'
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('on_tablet', HERE / 'on_tablet.py')
on_tablet = importlib.util.module_from_spec(spec)
spec.loader.exec_module(on_tablet)


def split(folder, stem):
    """STEM.mdt and its segments: the headers, then two of data. The joined image."""
    parts = [b'\x7fELF\x02\x01\x01'.ljust(64 + 3 * 56, b'\0'), b'code' * 100, b'data' * 10]
    head, places = bytearray(parts[0]), [0, 0x1000, 0x2000]
    struct.pack_into('<Q', head, 32, 64)
    struct.pack_into('<HH', head, 54, 56, 3)
    for i, (part, place) in enumerate(zip(parts, places)):
        struct.pack_into('<II6Q', head, 64 + 56 * i, 1 if i else 0, 0, place, 0, 0, len(part), len(part), 0)
    parts[0] = bytes(head)
    (folder / f'{stem}.mdt').write_bytes(parts[0])
    whole = bytearray(places[-1] + len(parts[-1]))
    for i, (part, place) in enumerate(zip(parts, places)):
        (folder / f'{stem}.b{i:02d}').write_bytes(part)
        whole[place:place + len(part)] = part
    return bytes(whole)


class Stage(unittest.TestCase):
    def test_joined_from_modem_a(self):
        asked = []
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            (root / 'image').mkdir()
            whole = split(root / 'image', 'fpapp')

            class Reader:
                def root(self, partition):
                    asked.append(partition)
                    return root

            @contextmanager
            def stock(shell):
                yield Reader()

            sys.path.insert(0, str(INSTALLER))
            import stock_firmware
            with mock.patch.object(stock_firmware, 'stock', stock):
                digest = on_tablet.stage(root / 'out.mbn', INSTALLER)
            self.assertEqual((root / 'out.mbn').read_bytes(), whole)
            self.assertEqual(digest, hashlib.sha256(whole).hexdigest())
            self.assertEqual(asked, ['modem_a'])

    def test_known_build(self):
        self.assertRegex(on_tablet.known(HERE / 'fp_message.h'), r'^[0-9a-f]{64}$')

    def test_kernel_lines_only_of_this_run(self):
        text = '[1] piano_fp_l9: now: on 1\n[2] usb serial ABC\n[3] rpmh: x\n'
        with mock.patch.object(on_tablet.subprocess, 'run', return_value=mock.Mock(stdout=text)):
            self.assertEqual(on_tablet.kernel_lines(), ['[1] piano_fp_l9: now: on 1', '[3] rpmh: x'])


if __name__ == '__main__':
    unittest.main()
