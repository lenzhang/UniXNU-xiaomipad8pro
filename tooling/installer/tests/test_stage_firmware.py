# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for stage-firmware Qualcomm split-ELF TA squashing."""
import importlib.machinery
import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))
LOADER = importlib.machinery.SourceFileLoader('stage_firmware', str(HERE / 'stage-firmware'))
SPEC = importlib.util.spec_from_loader('stage_firmware', LOADER)
stage_firmware = importlib.util.module_from_spec(SPEC)
LOADER.exec_module(stage_firmware)


class FakeShell:
    def __init__(self, root):
        self.root = Path(root)

    def path(self, text):
        return self.root / text.lstrip('/')


class FakeReader:
    def __init__(self, roots):
        self.roots = roots

    def root(self, partition):
        return self.roots[partition]


def make_elf64_mdt(segments):
    ehdr_size = 64
    phent_size = 56
    hdr = bytearray(ehdr_size + phent_size * len(segments))
    hdr[:6] = b'\x7fELF\x02\x01'
    struct.pack_into('<Q', hdr, 32, ehdr_size)
    struct.pack_into('<HH', hdr, 54, phent_size, len(segments))
    for i, (p_type, p_off, p_filesz) in enumerate(segments):
        struct.pack_into('<II6Q', hdr, ehdr_size + i * phent_size, p_type, 0, p_off, 0, 0, p_filesz, p_filesz, 0x1000)
    return bytes(hdr)


class StageFirmwareTest(unittest.TestCase):
    def test_squash_mdt_joins_segments_and_skips_optional_relro(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            image = root / 'modem/image'
            image.mkdir(parents=True)
            mdt = make_elf64_mdt([
                (0, 0x0, 0x100),           # header
                (1, 0x1000, 0x40),         # PT_LOAD
                (2, 0x2000, 0x10),         # PT_DYNAMIC (overlapped by seg 3)
                (1, 0x2000, 0x30),         # PT_LOAD covering seg 2
                (0x6474e552, 0x1000, 0x40),  # PT_GNU_RELRO (absent .b04 allowed)
                (0, 0x3000, 0x20),         # hash segment
            ])
            (image / 'devauth.mdt').write_bytes(mdt)
            (image / 'devauth.b00').write_bytes(mdt[:0x100])
            (image / 'devauth.b01').write_bytes(b'A' * 0x40)
            (image / 'devauth.b02').write_bytes(b'x' * 0x10)
            (image / 'devauth.b03').write_bytes(b'B' * 0x30)
            (image / 'devauth.b05').write_bytes(b'H' * 0x20)

            out = root / 'out'
            err = stage_firmware.stage_devauth(FakeShell(out), FakeReader({'modem_a': root / 'modem'}))
            self.assertIsNone(err)
            mbn = (out / stage_firmware.DEVAUTH_TARGET.lstrip('/')).read_bytes()
            self.assertEqual(len(mbn), 0x3020)
            self.assertEqual(mbn[0x1000:0x1040], b'A' * 0x40)
            self.assertEqual(mbn[0x2000:0x2030], b'B' * 0x30)
            self.assertEqual(mbn[0x3000:0x3020], b'H' * 0x20)

    def test_stage_devauth_reports_missing_load_segment(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            image = root / 'modem/image'
            image.mkdir(parents=True)
            mdt = make_elf64_mdt([(0, 0x0, 0x80), (1, 0x1000, 0x20)])
            (image / 'devauth.mdt').write_bytes(mdt)
            err = stage_firmware.stage_devauth(FakeShell(root / 'out'), FakeReader({'modem_a': root / 'modem'}))
            self.assertIn('devauth.b01', err)

    def test_stage_devauth_rejects_truncated_load_and_bad_phoff(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            image = root / 'modem/image'
            image.mkdir(parents=True)
            mdt = make_elf64_mdt([(0, 0x0, 0x80), (1, 0x1000, 0x20)])
            (image / 'devauth.mdt').write_bytes(mdt)
            (image / 'devauth.b01').write_bytes(b'short')
            err = stage_firmware.stage_devauth(FakeShell(root / 'out'), FakeReader({'modem_a': root / 'modem'}))
            self.assertIn('expected 32', err)
            bad = bytearray(120)
            bad[:6] = b'\x7fELF\x02\x01'
            struct.pack_into('<Q', bad, 32, (1 << 64) - 1)
            struct.pack_into('<HH', bad, 54, 56, 1)
            (image / 'devauth.mdt').write_bytes(bytes(bad))
            err = stage_firmware.stage_devauth(FakeShell(root / 'out'), FakeReader({'modem_a': root / 'modem'}))
            self.assertIn('invalid ELF64 program headers', err)


if __name__ == '__main__':
    unittest.main()
