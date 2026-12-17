"""Host-only checks of ESP staging with a synthetic one-pixel boot logo."""

import base64
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from pad_install import BOOT_LOGO_PATH, Esp, Install, Stop, boot_logo_result, userland_esp


def sha(data):
    return hashlib.sha256(data).hexdigest()


def response(data):
    text = base64.b64encode(data).decode()
    return f"BOOT_LOGO {sha(data)}\n{text}\nBOOT_LOGO_END\n"


PIXELS = b"\xff"
LOGO = struct.pack("<4s7I", b"PBLG", 1, 1, 1, 1, 1, len(PIXELS), zlib.crc32(PIXELS)) + PIXELS


class BootLogoTests(unittest.TestCase):
    def test_transport_checks_sha_and_crc(self):
        self.assertEqual(boot_logo_result(response(LOGO)), (LOGO, sha(LOGO)))
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            boot_logo_result(response(LOGO).replace(sha(LOGO), "0" * 64))
        with self.assertRaisesRegex(ValueError, "Invalid PBLG"):
            boot_logo_result(response(LOGO[:-1] + b"\x80"))

    def stage_fixture(self, work):
        install = Install.__new__(Install)
        install.run = work / "run"
        install.run.mkdir()
        install.env = {}
        install.log = Mock()
        install.remote = Mock(return_value=subprocess.CompletedProcess([], 0, response(LOGO)))
        source = work / "esp.img"
        source.write_bytes(b"source")
        esp = Esp(work, source, sha(b"source"), 1, 0, {"image": source.name}, frozenset(), None)
        common = Mock()
        return install, esp, common

    def test_stage_and_read_back_only_the_boot_logo(self):
        with tempfile.TemporaryDirectory() as directory:
            install, esp, common = self.stage_fixture(Path(directory))
            menu = {"EFI/UniXNU/unixnu.toml": b"menu"}
            common.fat32_read.side_effect = [
                {"problems": [], "sector_bytes": 4096, "files": menu},
                {"problems": [], "sector_bytes": 4096, "files": {**menu, BOOT_LOGO_PATH: LOGO}},
            ]

            def copy_file(argv, **kwargs):
                self.assertEqual(argv[-1], "::/" + BOOT_LOGO_PATH)
                self.assertEqual(Path(argv[-2]).read_bytes(), LOGO)
                Path(argv[3]).write_bytes(b"staged")

            with patch("pad_install.subprocess.run", side_effect=copy_file):
                updated = install.stage_boot_logo(esp, common)
            self.assertTrue(install.remote.call_args.kwargs["sensitive"])
            self.assertEqual(esp.image.read_bytes(), b"source")
            record = json.loads(updated.image.with_suffix(".json").read_text())
            self.assertEqual(record["files"][BOOT_LOGO_PATH], sha(LOGO))
            self.assertEqual(record["sha256"], sha(b"staged"))
            self.assertEqual(updated.sha, sha(b"staged"))
            with patch("pad_install.read_esp", return_value=esp) as read:
                self.assertIs(userland_esp(updated, None, common), esp)
                read.assert_called_once_with(esp.directory, None, common)

    def test_invalid_or_unavailable_generator_uses_original_candidate(self):
        with tempfile.TemporaryDirectory() as directory:
            install, esp, common = self.stage_fixture(Path(directory))
            for code, stdout in ((1, ""), (0, "missing response")):
                install.remote.return_value = subprocess.CompletedProcess([], code, stdout)
                self.assertIs(install.stage_boot_logo(esp, common), esp)
            common.fat32_read.assert_not_called()

    def test_wrong_read_back_stops_before_esp_write(self):
        with tempfile.TemporaryDirectory() as directory:
            install, esp, common = self.stage_fixture(Path(directory))
            common.fat32_read.side_effect = [
                {"problems": [], "files": {}},
                {"problems": [], "files": {BOOT_LOGO_PATH: b"wrong bitmap"}},
            ]
            with patch("pad_install.subprocess.run"), self.assertRaisesRegex(Stop, "SHA-256 read-back"):
                install.stage_boot_logo(esp, common)
            self.assertEqual(esp.image.read_bytes(), b"source")
            self.assertFalse((install.run / "esp-with-logo/esp.json").exists())


if __name__ == "__main__":
    unittest.main()
