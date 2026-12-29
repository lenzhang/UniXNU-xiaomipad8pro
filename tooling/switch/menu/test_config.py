#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for boot/menu unixnu.toml generation and updates."""
import contextlib
import io
from pathlib import Path
import sys
import tempfile
import tomllib
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO))

from menu import (  # noqa: E402
    DEFAULT_FALLBACK_TIMEOUT,
    DEFAULT_MULTI_TIMEOUT,
    LAYOUTS,
    LinuxEntry,
    MacosEntry,
    generate_unixnu_toml,
    installer_directory,
    parse_unixnu_toml,
    set_default_system,
    set_installer,
)
from menu.config import main as cli_main  # noqa: E402


class MenuConfigTests(unittest.TestCase):
    def test_single_os_hides_menu_by_default(self):
        text = generate_unixnu_toml(LAYOUTS["macos"])
        doc = tomllib.loads(text)
        self.assertEqual(doc["version"], 1)
        self.assertEqual(doc["boot"]["default"], "macos")
        self.assertEqual(doc["boot"]["timeout"], 0)
        self.assertEqual(doc["boot"]["fallback_timeout"], DEFAULT_FALLBACK_TIMEOUT)
        self.assertEqual(doc["ui"]["title"], "Xiaomi Pad 8 Pro")
        ids = [e["id"] for e in doc["entry"]]
        self.assertEqual(ids, ["macos", "reset", "shutdown", "fastboot"])
        mac = doc["entry"][0]
        self.assertEqual(mac["type"], "xnu")
        self.assertEqual(mac["path"], "/EFI/UniXNU/Payloads/kernel.macho")

    def test_all_four_installer_layouts(self):
        expected = {
            "macos": (["macos", "reset", "shutdown", "fastboot"], 0, False),
            "android-macos": (["macos", "android", "reset", "shutdown", "fastboot"], DEFAULT_MULTI_TIMEOUT, False),
            "linux-macos": (["macos", "linux", "reset", "shutdown", "fastboot"], DEFAULT_MULTI_TIMEOUT, True),
            "android-linux-macos": (
                ["macos", "linux", "android", "reset", "shutdown", "fastboot"],
                DEFAULT_MULTI_TIMEOUT,
                True,
            ),
        }
        for layout_name, (want_ids, want_timeout, has_linux) in expected.items():
            text = generate_unixnu_toml(LAYOUTS[layout_name])
            doc = tomllib.loads(text)
            self.assertEqual([e["id"] for e in doc["entry"]], want_ids)
            self.assertEqual(doc["boot"]["timeout"], want_timeout)
            self.assertEqual(doc["boot"]["default"], "macos")
            if has_linux:
                self.assertEqual(doc["driver"], [{"path": "/EFI/UniXNU/Ext4Dxe.efi", "connect": True}])
                linux = next(e for e in doc["entry"] if e["id"] == "linux")
                self.assertEqual(linux["volume"], "linux_rootfs")
                self.assertEqual(linux["path"], "/boot/piano/vmlinuz")
                self.assertEqual(linux["initrd"], "/boot/piano/initrd.img")
                self.assertEqual(linux["dtb"], "/boot/piano/dtb")
                self.assertEqual(linux["args_file"], "/boot/piano/cmdline")
            else:
                self.assertNotIn("driver", doc)

    def test_multi_os_mac_style_zero_timeout_and_android_action(self):
        text = generate_unixnu_toml(
            ("android", "macos", "linux"),
            default="linux",
            timeout=0,
            linux=LinuxEntry(
                title="Ubuntu 24.04",
                path="/EFI/LINUX/Image",
                initrd="/EFI/LINUX/initrd.img",
                dtb="/EFI/LINUX/sm8750-piano.dtb",
                args="root=PARTLABEL=linux_rootfs rw quiet",
            ),
        )
        parsed = parse_unixnu_toml(text)
        self.assertEqual(parsed["systems"], ("macos", "linux", "android"))
        self.assertEqual(parsed["default"], "linux")
        self.assertEqual(parsed["timeout"], 0)
        by_id = {e["id"]: e for e in parsed["entries"]}
        self.assertEqual(by_id["android"], {
            "id": "android",
            "title": "Android",
            "type": "action",
            "action": "android",
        })
        self.assertEqual(by_id["linux"]["args"], "root=PARTLABEL=linux_rootfs rw quiet")
        self.assertEqual(by_id["linux"]["dtb"], "/EFI/LINUX/sm8750-piano.dtb")

    def test_set_default_preserves_comments_drivers_and_custom_fields(self):
        initial = (
            generate_unixnu_toml(
                LAYOUTS["android-linux-macos"],
                macos=MacosEntry(path="/EFI/UniXNU/Payloads/kernel.macho", args="-v"),
                linux=LinuxEntry(args="console=tty0"),
            )
            + "# operator note preserved across default switches\n"
        )
        initial = initial.replace('default = "macos"', 'default = "macos" # initial default', 1)
        updated = set_default_system(initial, "android")
        self.assertIn("# operator note preserved across default switches\n", updated)
        self.assertIn('default = "android" # initial default', updated)
        parsed = parse_unixnu_toml(updated)
        self.assertEqual(parsed["default"], "android")
        self.assertEqual(parsed["timeout"], DEFAULT_MULTI_TIMEOUT)
        doc = tomllib.loads(updated)
        self.assertEqual(doc["driver"], [{"path": "/EFI/UniXNU/Ext4Dxe.efi", "connect": True}])
        by_id = {e["id"]: e for e in parsed["entries"]}
        self.assertEqual(by_id["macos"]["args"], "-v")
        self.assertEqual(by_id["linux"]["args"], "console=tty0")

        macos_only = generate_unixnu_toml(LAYOUTS["macos"])
        with self.assertRaises(ValueError):
            set_default_system(macos_only, "linux")
        with self.assertRaises(ValueError):
            set_default_system(macos_only, "fastboot")

    def test_validation_errors(self):
        with self.assertRaises(ValueError):
            generate_unixnu_toml(())
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("windows",))
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos", "macos"))
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos",), default="android")
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos",), macos=MacosEntry(path="relative/BOOT.BIN"))
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("linux",), linux=LinuxEntry(dtb="firmware"))
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos",), timeout=-2)
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos",), fallback_timeout=0)

        custom_fb = parse_unixnu_toml(generate_unixnu_toml(("macos",), fallback_timeout=20))
        self.assertEqual(custom_fb["fallback_timeout"], 20)

    def test_installer_entry_added_and_moved_in_place(self):
        plain = generate_unixnu_toml(LAYOUTS["android-linux-macos"], default="linux")
        self.assertIsNone(installer_directory(plain))
        first = set_installer(plain, "EFI/piano-installer")
        self.assertTrue(first.startswith(plain))
        self.assertEqual(installer_directory(first), "EFI/piano-installer")

        # The user's title, comments and the entries around it stay.
        edited = first.replace("Install and update", "Setup") + "# operator note\n[[entry]]\nid = \"last\"\ntype = \"linux\"\npath = \"/x\"\n"
        moved = set_installer(edited, "EFI/piano-installer/0.17.0-0123abcd")
        self.assertEqual(moved, edited.replace("/EFI/piano-installer/", "/EFI/piano-installer/0.17.0-0123abcd/"))
        entry = next(e for e in parse_unixnu_toml(moved)["entries"] if e["id"] == "installer")
        self.assertEqual([entry[key].rpartition("/")[2] for key in ("path", "initrd", "dtb", "args_file")],
                         ["Image", "initramfs.img", "piano.dtb", "cmdline"])
        with self.assertRaises(ValueError):
            set_installer(edited.replace("initrd = \"/EFI/piano", "# initrd = \"/EFI/piano"), "EFI/piano-installer/0.17.0-0123abcd")

        # Indented table headers are valid TOML: moving the installer must leave every other entry untouched.
        indented = edited.replace("[[entry]]", "  [[entry]]")
        moved_indented = set_installer(indented, "EFI/piano-installer/0.17.0-0123abcd")
        self.assertEqual(moved_indented, indented.replace("/EFI/piano-installer/", "/EFI/piano-installer/0.17.0-0123abcd/"))
        before_others = {e["id"]: e for e in parse_unixnu_toml(indented)["entries"] if e["id"] != "installer"}
        after_others = {e["id"]: e for e in parse_unixnu_toml(moved_indented)["entries"] if e["id"] != "installer"}
        self.assertEqual(after_others, before_others)

    def test_failed_update_preserves_menu_and_removes_temp(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cfg = root / "unixnu.toml"
            self.assertEqual(cli_main(["generate", "--layout", "android-macos", "-o", str(cfg)]), 0)
            original = cfg.read_bytes()
            real_temp = tempfile.NamedTemporaryFile

            def full_disk(*args, **kwargs):
                file = real_temp(*args, **kwargs)
                file.write("partial")
                file.write = mock.Mock(side_effect=OSError("disk full"))
                return file

            for error, failure in (
                ("disk full", mock.patch.object(tempfile, "NamedTemporaryFile", side_effect=full_disk)),
                ("rename failed", mock.patch.object(Path, "replace", side_effect=OSError("rename failed"))),
            ):
                with self.subTest(error=error), failure:
                    with self.assertRaisesRegex(OSError, error):
                        cli_main(["default", str(cfg), "android"])
                    self.assertEqual(cfg.read_bytes(), original)
                    self.assertEqual(list(root.iterdir()), [cfg])

    def test_cli_roundtrip(self):
        with tempfile.TemporaryDirectory() as tmp:
            cfg = Path(tmp) / "unixnu.toml"
            self.assertEqual(cli_main(["generate", "--layout", "android-macos", "-o", str(cfg)]), 0)
            self.assertEqual(parse_unixnu_toml(cfg.read_text())["default"], "macos")
            self.assertEqual(cli_main(["default", str(cfg), "android"]), 0)
            self.assertEqual(parse_unixnu_toml(cfg.read_text())["default"], "android")


if __name__ == "__main__":
    unittest.main()
