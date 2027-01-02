#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run with nice -n 19. All block, nvmem, DT and package state is synthetic."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

REPO = Path(__file__).resolve().parents[3]
HERE = REPO / "tooling/switch"
LINUX = HERE / "linux"


class BootSwitchTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.bin = Path(tmp.name) / "cli"
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE", "-D_DARWIN_C_SOURCE",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        HERE / "tests/linux_cli.c", "-o", cls.bin], check=True)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.dt = self.work / "chosen/piano,installed-os"
        self.dt.parent.mkdir()
        self.dt.write_bytes(struct.pack(">I", 6))
        self.sdam = self.work / "byte"
        self.sdam.write_bytes(bytes(128))
        self.disk = self.work / "guard"
        self.disk.write_bytes(bytes(8192))
        self.env = dict(os.environ, BOOT_SWITCH_DT_DIR=str(self.work),
                        BOOT_SWITCH_NVMEM_DIR=str(self.work))
        self.env.pop("PKEXEC_UID", None)

    def cli(self, *args, ok=True, auto=False):
        extra = [] if auto else ["--mailbox-file", self.sdam]
        r = subprocess.run([self.bin, *args, "--no-reboot", *extra, "--nvram-file", self.disk],
                           env=self.env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0 if ok else 1, r.stderr)
        return r.stdout

    def test_target_gate_and_selector_byte(self):
        self.assertEqual(self.cli("list").strip(), "macos,android")
        self.cli("next", "ubuntu", ok=False)
        self.cli("default", "linux", ok=False)
        self.assertEqual(self.sdam.read_bytes(), bytes(128))
        self.dt.write_bytes(b"bad")
        self.cli("next", "android", ok=False)
        self.dt.write_bytes(struct.pack(">I", 0x8000000e))
        self.cli("default", "android")
        self.cli("next", "ubuntu")
        self.assertEqual(self.sdam.read_bytes()[73], 0xe7)
        self.cli("next", "macos")
        self.assertEqual(self.sdam.read_bytes()[73], 0xe6)
        self.sdam.write_bytes(b"Z" * 128)
        self.cli("next", "macos", ok=False)
        self.assertEqual(self.sdam.read_bytes(), b"Z" * 128)

    def test_without_a_password_only_a_restart_into_another_system(self):
        as_user = dict(self.env, PKEXEC_UID="1000")

        def run(command):
            done = subprocess.run([self.bin, *command.split()], env=as_user, capture_output=True, text=True)
            return done.returncode, "use sudo" in done.stderr
        for command in ("default linux", "clear-attempts", "dump", "boot-stage", "list", "next menu", "next fastboot",
                        "next macos --no-reboot", f"next macos --nvram-file {self.disk}"):
            self.assertEqual(run(command), (2, True), command)
        for entry in sorted(LINUX.glob("*.desktop")):
            command = re.search(r"^Exec=/usr/bin/pkexec /usr/bin/boot-switch (.*)$", entry.read_text(), re.M)[1]
            self.assertFalse(run(command)[1], command)

    def test_temporary_start_preserves_pending_request_and_guard(self):
        self.cli("next", "fastboot")
        before = (self.disk.read_bytes(), self.sdam.read_bytes())
        self.dt.with_name("piano,temporary").write_bytes(struct.pack(">I", 1))
        self.cli("next", "macos", ok=False)
        self.cli("default", "android", ok=False)
        self.cli("clear-attempts", ok=False)
        self.assertEqual(before, (self.disk.read_bytes(), self.sdam.read_bytes()))

    def test_sdam_sysfs_discovery(self):
        node = self.work / "spmi_sdam2"
        node.mkdir()
        (node / "nvmem").symlink_to(self.sdam)
        (node / "of_node").mkdir()
        self.cli("next", "android", auto=True, ok=False)
        (node / "of_node").rmdir()
        (self.work / "sdam@7100").mkdir()
        (node / "of_node").symlink_to(self.work / "sdam@7100")
        self.cli("next", "android", auto=True)
        self.assertEqual(self.sdam.read_bytes()[73], 0xe1)

    def test_boot_stage_and_clear(self):
        record = struct.pack("<4sII6B", b"BGRD", 1, 12, 0, 2, 3, 1, 0xb2, 0xb4).ljust(60, b"\0")
        self.disk.write_bytes((record + struct.pack("<I", zlib.crc32(record))).ljust(8192, b"\0"))
        self.assertIn("macos:3", self.cli("dump"))
        self.cli("clear-attempts")
        self.assertIn("macos:0", self.cli("dump"))
        self.assertIn("current=uefi previous=xnu", self.cli("boot-stage"))
        for i, target in enumerate(("menu", "fastboot"), 4):
            self.cli("next", target)
            self.assertEqual(self.disk.read_bytes()[(i % 2)*4096 + 18], i)
            self.assertEqual(self.sdam.read_bytes()[73], 0xe2)

    def test_tryexec_replaces_stale_links(self):
        run = self.work / "run"
        for mask, names in ((6, ["android", "macos"]), (4, ["macos"]), (8, [])):
            self.dt.write_bytes(struct.pack(">I", mask))
            subprocess.run([sys.executable, LINUX / "sync-desktop-links", "--dt-prop", self.dt,
                            "--run-dir", run], check=True)
            self.assertEqual(sorted(p.name for p in run.iterdir()), names)
            for name in names:
                self.assertEqual(os.readlink(run / name), "/usr/bin/boot-switch")

    def test_offline_upgrade(self):
        dest = self.work / "offline root"
        old = dest / "usr/local/share/applications/piano-restart-hyperos.desktop"
        old.parent.mkdir(parents=True)
        old.write_text("old")
        stage = dest / "var/lib/piano/switch/ubuntu"
        stage.mkdir(parents=True)
        (stage / "kernel.json").write_text('{"abl_display_handover":true}')
        # Synthetic headers and markers only, no executable payloads.
        hdr = bytearray(4096)
        hdr[:8] = b"ANDROID!"
        struct.pack_into("<I", hdr, 40, 4)
        struct.pack_into("<I", hdr, 12, 1)
        (stage / "init_boot.img").write_bytes(hdr + b"i")
        struct.pack_into("<II", hdr, 8, 256, 0)
        hdr[44:48] = b"test"
        stub = bytearray(256)
        stub[:2] = b"MZ"
        stub[56:60] = b"ARMd"
        struct.pack_into("<I4sH", stub, 60, 64, b"PE\0\0", 0xaa64)
        (stage / "boot.img").write_bytes(hdr + stub.ljust(4096, b"\0"))
        vendor = bytearray(4096)
        struct.pack_into("<8sII", vendor, 0, b"VNDRBOOT", 4, 4096)
        struct.pack_into("<IIQIIII", vendor, 2096, 2128, 1, 0, 108, 1, 108, 0)
        (stage / "vendor_boot.img").write_bytes(vendor + b"d")
        before = {p.name: p.read_bytes() for p in stage.iterdir()}
        env = dict(self.env, DESTDIR=str(dest), BOOT_SWITCH_BIN=str(self.bin))
        for slot in ("piano.a", "piano.b"):
            subprocess.run(["sh", LINUX / "install"], env=env, check=True)
            self.assertFalse(old.exists())
            self.assertEqual(os.readlink(dest / "boot/piano"), slot)
            self.assertEqual((dest / "boot/piano/vmlinuz").read_bytes(), stub)
            self.assertEqual({p.name: p.read_bytes() for p in stage.iterdir()}, before)
        (stage / "vendor_boot.img").write_bytes(b"short")
        failed = subprocess.run(["sh", LINUX / "install"], env=env, capture_output=True)
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual(os.readlink(dest / "boot/piano"), "piano.b")

    def test_linux_install_removes_retired_coexistence_artifacts(self):
        install_script = REPO / "tooling/switch/linux/install"
        subprocess.run(["sh", "-n", str(install_script)], check=True)

        destdir = self.work / "install-destdir"
        retired_files = (
            destdir / "usr/lib/piano/switch/ubuntu-set.d/50-piano-macos",
            destdir / "usr/share/applications/org.piano.macos.restart.desktop",
            destdir / "usr/share/polkit-1/actions/org.piano.macos.restart.policy",
            destdir / "usr/libexec/piano-macos/restart",
            destdir / "usr/libexec/piano-macos/reboot-macos",
            destdir / "usr/lib/piano/coexist/compose-coexist",
            destdir / "usr/lib/piano/coexist/avbtool.py",
        )
        for path in retired_files:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("legacy\n", encoding="utf-8")

        env = dict(os.environ, DESTDIR=str(destdir), BOOT_SWITCH_BIN=str(self.bin))
        subprocess.run(["sh", str(install_script)], env=env, check=True)

        for path in retired_files:
            self.assertFalse(path.exists(), f"retired file remained: {path}")
        self.assertFalse((destdir / "usr/libexec/piano-macos").exists())
        self.assertFalse((destdir / "usr/lib/piano/coexist").exists())

        installed_files = (
            destdir / "usr/bin/boot-switch",
            destdir / "usr/share/applications/org.piano.boot.macos.desktop",
            destdir / "usr/share/applications/org.piano.boot.android.desktop",
            destdir / "usr/share/polkit-1/actions/org.piano.boot.switch.policy",
            destdir / "usr/lib/piano/boot-switch/config.py",
            destdir / "usr/lib/piano/boot-switch/stage-uefi-linux",
            destdir / "usr/lib/piano/boot-switch/sync-desktop-links",
        )
        for path in installed_files:
            self.assertTrue(path.is_file(), f"missing installed file: {path}")
        self.assertEqual(
            os.readlink(destdir / "usr/lib/piano/switch/ubuntu-set.d/50-piano-uefi"),
            "/usr/lib/piano/boot-switch/stage-uefi-linux",
        )

        subprocess.run(["sh", str(install_script), "--uninstall"], env=env, check=True)
        for path in installed_files:
            self.assertFalse(path.exists(), f"file remained after uninstall: {path}")
        self.assertFalse((destdir / "usr/lib/piano/switch/ubuntu-set.d/50-piano-uefi").is_symlink())

    def test_linux_install_requires_dpkg_divert_for_dpkg_destdir(self):
        install_script = REPO / "tooling/switch/linux/install"
        destdir = self.work / "install-missing-divert-destdir"
        (destdir / "var/lib/dpkg").mkdir(parents=True)
        legacy = destdir / "usr/share/applications/piano-switch-to-android.desktop"
        content = "[Desktop Entry]\nName=Switch to Android\n"
        legacy.parent.mkdir(parents=True)
        legacy.write_text(content, encoding="utf-8")

        no_divert_bin = self.work / "no-divert-bin"
        no_divert_bin.mkdir()
        for tool in ("dirname", "mkdir", "install", "ln", "rm", "python3", "readlink", "cp", "mv", "sync"):
            found = shutil.which(tool)
            if found:
                (no_divert_bin / tool).symlink_to(found)
        sh_path = shutil.which("sh")
        env = dict(os.environ, DESTDIR=str(destdir), BOOT_SWITCH_BIN=str(self.bin), PATH=str(no_divert_bin))

        for extra_args in ((), ("--uninstall",)):
            res = subprocess.run([sh_path, str(install_script), *extra_args], env=env, text=True, capture_output=True)
            self.assertNotEqual(res.returncode, 0, f"expected failure without dpkg-divert for {extra_args or 'install'}")
            self.assertIn("dpkg-divert", res.stderr)
            self.assertEqual(legacy.read_text(encoding="utf-8"), content)
            self.assertFalse((destdir / "usr/bin/boot-switch").exists(), "install mutated DESTDIR before preflight failed")

    def test_linux_install_diverts_legacy_android_desktop_in_destdir(self):
        if shutil.which("dpkg-divert") is None:
            self.skipTest("dpkg-divert not available on host")
        install_script = REPO / "tooling/switch/linux/install"
        destdir = self.work / "install-divert-destdir"
        (destdir / "var/lib/dpkg").mkdir(parents=True)
        legacy = destdir / "usr/share/applications/piano-switch-to-android.desktop"
        diverted = destdir / "usr/share/applications/piano-switch-to-android.desktop.distrib"
        diversions_file = destdir / "var/lib/dpkg/diversions"
        content = "[Desktop Entry]\nName=Switch to Android\n"
        expected_stanza = [
            "/usr/share/applications/piano-switch-to-android.desktop",
            "/usr/share/applications/piano-switch-to-android.desktop.distrib",
            "piano-boot-switch",
        ]
        legacy.parent.mkdir(parents=True)
        legacy.write_text(content, encoding="utf-8")

        env = dict(os.environ, DESTDIR=str(destdir), BOOT_SWITCH_BIN=str(self.bin))
        subprocess.run(["sh", str(install_script)], env=env, check=True)
        self.assertFalse(legacy.exists(), "legacy Android desktop entry was not diverted")
        self.assertEqual(diverted.read_text(encoding="utf-8"), content)
        self.assertEqual(diversions_file.read_text(encoding="utf-8").splitlines(), expected_stanza)

        # Re-running install must be idempotent without duplicating the diversion stanza.
        subprocess.run(["sh", str(install_script)], env=env, check=True)
        self.assertFalse(legacy.exists())
        self.assertEqual(diverted.read_text(encoding="utf-8"), content)
        self.assertEqual(diversions_file.read_text(encoding="utf-8").splitlines(), expected_stanza)

        # --uninstall restores the original file and removes the diversion.
        subprocess.run(["sh", str(install_script), "--uninstall"], env=env, check=True)
        self.assertEqual(legacy.read_text(encoding="utf-8"), content)
        self.assertFalse(diverted.exists(), "diverted .distrib file remained after uninstall")
        self.assertEqual(diversions_file.read_text(encoding="utf-8").splitlines(), [])


if __name__ == "__main__":
    unittest.main()
