# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Link Piano's host driver tests against the installer's bytes."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ROOT))
from tooling.persist.volumes import system_disk as sd


class Store(unittest.TestCase):
    def run_case(self, name, *args, include={}):
        with tempfile.TemporaryDirectory() as folder:
            for file, text in include.items():
                (Path(folder) / file).write_text(text)
            exe = Path(folder) / name
            src = ROOT / 'package/NativeRamBlock/tests' / (name + '.cpp')
            subprocess.run(['clang++', '-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I', folder, src, '-o', exe], check=True)
            subprocess.run([exe, *args], check=True)

    def test_header_last(self):
        with tempfile.TemporaryDirectory() as folder:
            h, identity, disk, payload, final = [Path(folder) / name for name in ('header', 'digest', 'disk', 'body', 'last')]
            logical = sd.MIB
            pages = logical // sd.PAGE
            disk.write_bytes(b'A' * sd.PAGE + bytes(logical - 2 * sd.PAGE) + b'B' * sd.PAGE)
            identity.write_text(sd.logical_hash(logical, []))
            h.write_bytes(sd.store_header(pages, pages))
            size = (1 + sd.bitmap_blocks(pages) + pages) * sd.PAGE
            _, count, _ = sd.store_image(disk, payload, size)
            sd.store_header_image(final, size, pages, count)
            self.run_case('persist_system', h, identity, disk, payload, final)

    def test_unmap(self):
        self.run_case('data-unmap')

    def test_unmap_across_a_sleep(self):
        text = (ROOT / 'package/NativeRamBlock/NativeRamBlock.cpp').read_text()
        body = text[text.index('  if (storeUnmap) {', text.index('NativeRamBlock::doUnmap(')):]
        self.run_case('unmap-suspend', include={'unmap_body.inc': body[:body.index('\n  }\n') + 5]})

    def test_reset(self):
        self.run_case('persist_writeback')


if __name__ == '__main__':
    unittest.main()
