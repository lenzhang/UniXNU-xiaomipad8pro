#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""gfpia_on_tablet.py: the models out of a made-up library, the files it leaves, and the keyboard daemon's way out and back."""
from contextlib import contextmanager
import hashlib
from pathlib import Path
import signal
import struct
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(HERE), str(HERE / 'tests'), str(HERE.parents[1] / 'installer')]
sys.dont_write_bytecode = True
import gfpia_on_tablet as ours  # noqa: E402
import on_tablet  # noqa: E402
from test_on_tablet import split  # noqa: E402


def library(symbols, base=0x4000):
    """A 64-bit ELF library with these dynamic symbols {name: bytes}, loaded BASE above its place in the file."""
    names, table, data = b'\0', bytes(24), b''
    start = 64 + 2 * 56
    data_at = start + 24 * (len(symbols) + 1) + sum(len(n) + 1 for n in symbols) + 1
    for name, content in symbols.items():
        table += struct.pack('<IBBHQQ', len(names), 17, 0, 1, base + data_at + len(data), len(content))
        names += name.encode() + b'\0'
        data += content
    body = table + names + data
    dynamic = struct.pack('<8Q', 6, base + start, 5, base + start + len(table), 10, len(names), 0, 0)
    end = start + len(body)
    head = bytearray(64)
    head[:5] = b'\x7fELF\x02'
    struct.pack_into('<Q', head, 32, 64)
    struct.pack_into('<HH', head, 54, 56, 2)
    return bytes(head) + struct.pack('<II6Q', 1, 4, 0, base, base, end, end, 0) + \
        struct.pack('<II6Q', 2, 6, end, base + end, base + end, len(dynamic), len(dynamic), 0) + body + dynamic


class Models(unittest.TestCase):
    def test_symbol(self):
        image = library({'other': b'no', 'wanted': b'model' * 9, 'wanted_too': b'x'})
        self.assertEqual(ours.symbol(image, 'wanted', 45), b'model' * 9)
        self.assertEqual(ours.symbol(image, 'wanted_too', 1), b'x')
        for name, size, says in (('wanted', 44, 'has 45 bytes'), ('missing', 1, 'no missing'), ('want', 1, 'no want')):
            with self.assertRaisesRegex(ValueError, says):
                ours.symbol(image, name, size)

    def test_stage(self):
        contents = {label: bytes([n + 1]) * size for n, (label, size) in enumerate(ours.MODELS.values())}
        hal, asked = library(contents), []
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            for folder in ('image', 'lib64', 'out'):
                (root / folder).mkdir()
            app = split(root / 'image', 'gfpia')
            (root / 'lib64' / 'libgf_hal.so').write_bytes(hal)

            class Reader:
                def root(self, partition):
                    asked.append(partition)
                    return root

            @contextmanager
            def stock(shell):
                yield Reader()

            import stock_firmware
            with mock.patch.object(stock_firmware, 'stock', stock):
                digests = ours.stage(root / 'out', on_tablet.HERE.parents[1] / 'installer')
            self.assertEqual({p.name: p.read_bytes() for p in (root / 'out').iterdir()},
                             {'gfpia.mbn': app, **{file: contents[label] for file, (label, _) in ours.MODELS.items()}})
        self.assertEqual(asked, ['modem_a', 'odm_a'])
        self.assertEqual(digests, {'GFPIA_SHA256': hashlib.sha256(app).hexdigest(), 'GF_HAL_SHA256': hashlib.sha256(hal).hexdigest()})

    def test_the_header_names_both_builds_and_sizes(self):
        header = HERE / 'gf_message.h'
        for name in ('GFPIA_SHA256', 'GF_HAL_SHA256'):
            self.assertRegex(on_tablet.known(header, name), r'^[0-9a-f]{64}$')
        for name, (_, size) in zip(('GF_ASP_SIZE', 'GF_PALM_SIZE'), ours.MODELS.values()):
            self.assertIn(f'#define {name} 0x{size:x}u', header.read_text())


class Daemon(unittest.TestCase):
    def run_with(self, found, states, fails=False):
        did = []
        with mock.patch.object(ours, 'daemon', return_value=found), mock.patch.object(ours, 'status', side_effect=states), \
             mock.patch.object(ours.os, 'kill', side_effect=lambda pid, number: did.append((pid, number))), \
             mock.patch.object(ours.time, 'sleep'), mock.patch('builtins.print'):
            try:
                with ours.without_daemon(wait=0):
                    did.append('run')
                    if fails:
                        raise RuntimeError
            except RuntimeError:
                did.append('failed')
        return did

    def test_out_and_back(self):
        stopped = [(70, signal.SIGSTOP), (71, signal.SIGTERM)]
        zombie, alive = ('piano-keyboard-auth', 'Z', 70), ('piano-keyboard-auth', 'S', 70)
        self.assertEqual(self.run_with((71, 70), [alive, zombie]), stopped + ['run', (70, signal.SIGCONT)])
        self.assertEqual(self.run_with((71, 70), [None], fails=True), stopped + ['run', (70, signal.SIGCONT), 'failed'])

    def test_nothing_to_stop(self):
        self.assertEqual(self.run_with(None, []), ['run'])
        self.assertEqual(self.run_with((71, 1), []), ['run'])   # its parent would be init: never stopped

    def test_it_does_not_end(self):
        with mock.patch.object(ours.time, 'monotonic', side_effect=range(0, 1000, 3)):
            did = self.run_with((71, 70), [('piano-keyboard-auth', 'D', 70)] * 9)
        self.assertEqual((did[-2:], 'run' in did), ([(70, signal.SIGCONT), 'failed'], False))


if __name__ == '__main__':
    unittest.main()
