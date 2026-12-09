# SPDX-License-Identifier: GPL-2.0-or-later
"""tooling/regress/pmset_guard.py: no tool of this repo writes persistent pmset timers (defaults-audit C8)."""
import importlib.util
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent.parent
spec = importlib.util.spec_from_file_location("pmset_guard", HERE.parent / "pmset_guard.py")
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)


class PmsetGuardTests(unittest.TestCase):
    def test_no_tool_or_script_of_the_repo_writes_pmset_timers(self):
        own = ("tooling/regress/pmset_guard.py:", "tooling/regress/tests/test_pmset_guard.py:")   # its docs and its examples
        found = [hit for root in (REPO / "tooling", REPO / "scripts") for hit in guard.hits(str(root))
                 if not any(name in hit for name in own)]
        self.assertEqual(found, [])

    def test_the_leaked_forms_are_caught_and_holds_reads_and_restores_are_not(self):
        bad = ["pmset -a sleep 0 displaysleep 0 disksleep 0 powermode 2 >/dev/null 2>&1",
               "  rsudo '/usr/bin/pmset -a displaysleep 0 sleep 0; /usr/bin/pmset -g | grep sleep' > x",
               "sudo pmset -c sleep 0 displaysleep 15", "pmset displaysleep 0", "/usr/bin/pmset -b disksleep 10"]
        good = ["caffeinate -dimsu -t 2000 &", "pmset -g custom", "pmset relative wake 90 && pmset sleepnow",
                "# pmset -a sleep 0 (an old note)", "pmset -c displaysleep 10 sleep 1 disksleep 10   # pmset-restore: stock",
                "pmset -g | grep -E '^ *(displaysleep|sleep) '", 'pmset "$flag" "$1" "$2"']
        with tempfile.TemporaryDirectory() as root:
            for i, line in enumerate(bad + good):
                Path(root, f"f{i}.sh").write_text(line + "\n")
            found = sorted(guard.hits(root))
        self.assertEqual(len(found), len(bad), found)
        self.assertTrue(all(any(f"/f{i}.sh:1:" in hit for hit in found) for i in range(len(bad))))


if __name__ == "__main__":
    unittest.main()
