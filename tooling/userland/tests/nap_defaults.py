# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline source and upgrade fixtures for piano-pmset-defaults. Run with python3 -I."""
from pathlib import Path
import hashlib
import plistlib
import subprocess
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "piano-pmset-defaults.sh"
BATTERY = """Battery Power:
 sleep             37
 displaysleep      11
 standby           1
 hibernatemode     3
 powernap          1
 tcpkeepalive      1
"""
AC = """AC Power:
 sleep             1
 displaysleep      10
 powernap          0
"""
OLD = "battery applied sleep 5 displaysleep 5 hibernatemode 0 standby 0 powernap 0 tcpkeepalive 0\n"


class Defaults(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.prefs = self.root / "Library/Preferences/com.apple.PowerManagement.plist"
        self.prefs.parent.mkdir(parents=True)
        self.mark = self.root / "private/var/db/piano-userland/pmset-defaults"
        self.mark.parent.mkdir(parents=True)
        for name, body in {
            "logger": "exit 0",
            "pmset": '''case "$*" in
  "-g custom") cat "$PIANO_USERLAND_ROOT/custom" ;;
  *) echo "$*" >> "$PIANO_USERLAND_ROOT/writes" ;;
esac''',
        }.items():
            stub = self.root / name
            stub.write_text("#!/bin/sh\n" + body + "\n")
            stub.chmod(0o755)

    def boot(self, custom):
        (self.root / "custom").write_text(custom)
        writes = self.root / "writes"
        writes.write_text("")
        env = {"PIANO_USERLAND_ROOT": str(self.root), "PATH": f"{self.root}:/bin:/usr/bin"}
        subprocess.run(["/bin/sh", SCRIPT], env=env, capture_output=True, check=True, timeout=10)
        return writes.read_text().splitlines()

    def test_battery_only_then_ac(self):
        self.assertEqual(self.boot(BATTERY), [])
        self.assertEqual(self.boot(BATTERY + AC), ["-c sleep 0", "-c displaysleep 15", "-b powernap 0"])
        self.assertEqual(self.mark.read_text().splitlines()[0], "battery applied powernap 0")
        # Once: what it reads later is somebody's choice.
        self.assertEqual(self.boot(BATTERY + AC), [])

    def test_nap_where_the_timers_are_the_owners(self):
        self.mark.write_text("ac skipped the owner's AC Power timers were there first\n")
        self.assertEqual(self.boot(BATTERY + AC), ["-b powernap 0"])
        self.assertEqual(self.boot(BATTERY + AC), [])

    def test_no_nap_key(self):
        self.assertEqual(self.boot(BATTERY.replace(" powernap          1\n", "") + AC), ["-c sleep 0", "-c displaysleep 15"])
        self.assertNotIn("battery", self.mark.read_text())

    def test_nap_written_along_with_our_timers(self):
        """pmset wrote the battery's values along with the AC timers it was asked for: nobody's choice. Written since: somebody's."""
        for later, calls, line in ((False, ["-b powernap 0"], "battery applied powernap 0"),
                                   (True, [], "battery skipped Power Nap was set there first")):
            self.prefs.write_bytes(plistlib.dumps({
                "Battery Power": {"DarkWakeBackgroundTasks": 1},
                "AC Power": {"System Sleep Timer": 0, "Display Sleep Timer": 15},
            }))
            ours = hashlib.sha256(self.prefs.read_bytes()).hexdigest()
            self.mark.write_text("ac applied sleep 0 displaysleep 15\nprefs %s\n" % ours)
            if later:
                self.prefs.write_bytes(self.prefs.read_bytes() + b"\n")
            self.assertEqual(self.boot(BATTERY + AC), calls)
            self.assertEqual(self.mark.read_text().splitlines()[0], line)
            self.assertEqual(self.boot(BATTERY + AC), [])

    def test_battery_choices_without_timer_keys(self):
        choices = {"Standby Enabled": 1, "Hibernate Mode": 3, "DarkWakeBackgroundTasks": 1, "TCPKeepAlivePref": 1}
        self.prefs.write_bytes(plistlib.dumps({"Battery Power": choices}))
        self.assertEqual(self.boot(AC + BATTERY), ["-c sleep 0", "-c displaysleep 15"])

    def test_upgrade_with_unfinished_battery_settings(self):
        self.mark.write_text(OLD.replace(" standby 0", "").replace(" powernap 0", "") +
                             "ac applied sleep 0 displaysleep 15\n")
        self.prefs.write_bytes(plistlib.dumps({
            "Battery Power": {"System Sleep Timer": 5, "Display Sleep Timer": 5,
                              "Standby Enabled": 1, "DarkWakeBackgroundTasks": 1},
            "AC Power": {"System Sleep Timer": 0, "Display Sleep Timer": 15},
        }))
        for custom in (AC, AC + BATTERY, BATTERY + AC):
            self.assertEqual(self.boot(custom), [])

    def test_late_ac_with_owner_timer(self):
        self.prefs.write_bytes(plistlib.dumps({"AC Power": {"System Sleep Timer": 17}}))
        self.assertEqual(self.boot(BATTERY), [])
        self.assertEqual(self.boot(BATTERY + AC), ["-b powernap 0"])


if __name__ == "__main__":
    unittest.main()
