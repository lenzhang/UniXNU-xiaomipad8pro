#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tooling/k27/read-sleep-forensics.py (Origin: yzddmr6/onepluspad-2pro-macos
tests/tools/test_read_sleep_forensics.py at 8ba1bacd308cd8c9f370867ffa0f331450a854c4)."""

import errno
import importlib.util
import io
import json
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parent.parent.parent
TOOL = REPO / "tooling" / "k27" / "read-sleep-forensics.py"

SPEC = importlib.util.spec_from_file_location("read_sleep_forensics", TOOL)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class ReadSleepForensicsTest(unittest.TestCase):
    def test_the_kernels_offset_and_reasons(self) -> None:
        """The offset and the reasons' names are those of the piano_pm.c the patch series makes."""
        added = {}
        for patch in sorted((REPO / "patches" / "k27").glob("0*.patch")):
            for line in patch.read_text(encoding="utf-8").splitlines():
                m = re.match(r"\+#define (PIANO_SLEEP_SDAM_OFFSET|PIANO_WAKE_[A-Z_]+)\s+(\w+?)u?(?:\s|$)", line)
                if m:
                    added[m.group(1)] = int(m.group(2), 0)
        self.assertEqual(MOD.DEFAULT_SDAM_OFFSET, added.pop("PIANO_SLEEP_SDAM_OFFSET"))
        names = {"NONE": "none", "SCHED": "rtc"}
        self.assertEqual(MOD.WAKE_REASON_NAMES, {
            value: names.get(key[11:], key[11:].lower().replace("_", "-")) for key, value in added.items()})

    def test_sysfs_discovery_and_json_cli(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            nvmem_dev = root / "nvmem" / "spmi_sdam2"
            of_node = root / "dt" / "nvram@7100"
            (of_node / "reboot-reason@48").mkdir(parents=True)
            (of_node / "name").write_bytes(b"nvram\x00")
            nvmem_dev.mkdir(parents=True)
            (nvmem_dev / "of_node").symlink_to(of_node)

            buf = bytearray(0x80)
            buf[0x48] = 0x05
            struct.pack_into("<HHHBB", buf, 0x68, 103, 14, 0, 0, 0x10 | 0x01 | 0x02)
            (nvmem_dev / "nvmem").write_bytes(bytes(buf))

            debugfs = root / "debug"
            pon_dir = debugfs / "regmap" / "spmi0-00-pon@1300"
            pon_dir.mkdir(parents=True)
            (pon_dir / "registers").write_text("1308: 80\n1309: 02\n130c: 20\n1310: 00\n", encoding="utf-8")
            (debugfs / "qcom_aoss_reset").write_text("watchdog_reset\n", encoding="utf-8")

            cmdline = root / "cmdline"
            cmdline.write_text("root=/dev/sda1 androidboot.bootreason=reboot\n", encoding="utf-8")

            proc = subprocess.run(
                [
                    sys.executable,
                    str(TOOL),
                    "--nvmem-root", str(root / "nvmem"),
                    "--debugfs-root", str(debugfs),
                    "--proc-cmdline", str(cmdline),
                    "--json",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            payload = json.loads(proc.stdout)
            self.assertEqual(payload["sdam2"]["poll_offset"], 0x68)
            self.assertEqual(payload["sdam2"]["format_version"], 1)
            self.assertEqual(payload["sdam2"]["elapsed_s"], 103)
            self.assertEqual(payload["sdam2"]["poll_count"], 14)
            self.assertEqual(payload["sdam2"]["wake_irq"], 0)
            self.assertEqual(payload["sdam2"]["wake_reason"], 0)
            self.assertEqual(payload["sdam2"]["wake_reason_name"], "none")
            self.assertTrue(payload["sdam2"]["cxsd_inc"])
            self.assertTrue(payload["sdam2"]["ddr_inc"])
            self.assertFalse(payload["sdam2"]["aosd_inc"])
            self.assertFalse(payload["sdam2"]["exited"])
            self.assertEqual(payload["sdam2"]["reboot_reason"], 0x05)
            self.assertEqual(payload["pon"]["values"]["PON_REASON1 (0x1308)"], "0x80")
            self.assertEqual(payload["pon"]["values"]["PON_WARM_RESET_REASON1 (0x1309)"], "0x02")
            self.assertEqual(payload["pon"]["values"]["POFF_REASON1 (0x130c)"], "0x20")
            self.assertIn("qcom_aoss_reset=watchdog_reset", payload["aoss"]["reasons"])

    def test_reads_sdam2_from_0x40_only(self) -> None:
        """Like Linux qcom-spmi-sdam: a read that starts below 0x40 fails with EINVAL."""
        buf = bytearray(0x80)
        struct.pack_into("<HHHBB", buf, 0x68, 101, 10, 261, 7, 0x10 | 0x01 | 0x02 | 0x04 | 0x08)
        buf[0x48] = 0x01

        class Sdam(io.BytesIO):
            def read(self, size=-1):
                if self.tell() < 0x40:
                    raise OSError(errno.EINVAL, "Invalid SDAM offset")
                return super().read(size)

        with mock.patch.object(MOD, "open", lambda *_a, **_k: Sdam(bytes(buf)), create=True):
            data = MOD.read_sdam2(Path("nvmem"))
        info = MOD.decode_sdam2(data, 0x68, 0x48)
        self.assertEqual(
            (info["format_version"], info["elapsed_s"], info["poll_count"], info["wake_irq"],
             info["wake_reason"], info["wake_reason_name"], info["cxsd_inc"], info["ddr_inc"],
             info["aosd_inc"], info["exited"], info["reboot_reason"]),
            (1, 101, 10, 261, 7, "irq", True, True, True, True, 0x01),
        )

    def test_packed_v1_timer_and_zero_roundtrip(self) -> None:
        buf = bytearray(0x80)
        info0 = MOD.decode_sdam2(bytes(buf), 0x68, 0x48)
        self.assertEqual(info0["format_version"], 0)
        self.assertEqual(info0["wake_reason_name"], "none")

        struct.pack_into("<HHHBB", buf, 0x68, 600, 60, 0, 6, 0x10 | 0x01 | 0x02 | 0x08)
        info1 = MOD.decode_sdam2(bytes(buf), 0x68, 0x48)
        self.assertEqual(info1["format_version"], 1)
        self.assertEqual(info1["elapsed_s"], 600)
        self.assertEqual(info1["poll_count"], 60)
        self.assertEqual(info1["wake_irq"], 0)
        self.assertEqual(info1["wake_reason_name"], "timer")
        self.assertTrue(info1["cxsd_inc"] and info1["ddr_inc"] and info1["exited"])
        self.assertFalse(info1["aosd_inc"] or info1["came_back"])

        # Bit 5: the loop came back from its first idle (a suspend that reset before it never did).
        back = bytearray(0x80)
        struct.pack_into("<HHHBB", back, 0x68, 20, 2, 0, 0, 0x10 | 0x20 | 0x01)
        info_back = MOD.decode_sdam2(bytes(back), 0x68, 0x48)
        self.assertEqual((info_back["format_version"], info_back["came_back"], info_back["cxsd_inc"]), (1, True, True))

    def test_the_marks_of_k27_0228_keep_the_format(self) -> None:
        for flags, want in ((0x10 | 0x20 | 0x40, (1, True, False)), (0x10 | 0x80, (1, False, True)), (0x10, (1, False, False))):
            rec = bytearray(0x80)
            struct.pack_into("<HHHBB", rec, 0x68, 20, 2, 0, 0, flags)
            info = MOD.decode_sdam2(bytes(rec), 0x68, 0x48)
            self.assertEqual((info["format_version"], info["ss3_allowed"], info["first_suspend_lost"]), want)

    def test_rejects_short_sdam_image(self) -> None:
        with self.assertRaises(ValueError):
            MOD.decode_sdam2(b"\x00" * 0x6A, 0x68, 0x48)


if __name__ == "__main__":
    unittest.main()
