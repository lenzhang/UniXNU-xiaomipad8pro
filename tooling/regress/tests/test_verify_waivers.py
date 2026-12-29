#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""verify-waivers.py on regress1 outputs shaped like the pad2 S36p45/S36p46 installs (3 known rows) and the cases it must refuse."""
import runpy
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / "verify-waivers.py"
NS = runpy.run_path(str(TOOL))
JUDGE, LOAD = NS["judge"], NS["load_table"]
TABLE = LOAD(HERE.parent / "known-verify-waivers.tsv")
DERIVE = HERE.parents[1] / "release" / "derive-step36p16-installers.py"


def row(status, name, detail="x"):
    return f"{status:<7} {name:<30} row 8: {detail}"


def result(fail=0, timeout=0, error=0):
    ok = fail + timeout + error == 0
    return (f"RESULT {'PASS' if ok else 'FAIL'} (PASS=24 FAIL={fail} SKIP=6 TIMEOUT={timeout} ERROR={error}; "
            "4 attended rows not run; TSV x)")


KNOWN3 = [row("FAIL", "backlight-auto"), row("FAIL", "aerial-hw-decode"), row("FAIL", "aerial-one-session")]
PASSES = [row("PASS", "cpus-8-online"), row("PASS", "wifi-menu-join-600-ping")]


class Judge(unittest.TestCase):
    def test_pad2_known_three_are_waived(self):
        waived, message = JUDGE("pad2", "\n".join(PASSES + KNOWN3 + [result(fail=3)]), TABLE)
        self.assertTrue(waived, message)
        self.assertIn("INSTALL-DISPOSITION 20261216-s36p45-pad2", message)

    def test_a_subset_of_the_known_rows_is_waived(self):
        waived, message = JUDGE("pad2", "\n".join(PASSES + KNOWN3[1:3] + [result(fail=2)]), TABLE)
        self.assertTrue(waived, message)

    def test_any_other_failing_row_blocks(self):
        text = "\n".join(PASSES + KNOWN3 + [row("FAIL", "wifi-menu-join-600-ping"), result(fail=4)])
        waived, message = JUDGE("pad2", text, TABLE)
        self.assertFalse(waived)
        self.assertIn("wifi-menu-join-600-ping", message)

    def test_video_arena_kva_failure_is_not_waived_on_either_pad(self):
        for unit in ("pad1", "pad2"):
            with self.subTest(unit=unit):
                waived, message = JUDGE(unit, "\n".join(PASSES + [row("FAIL", "video-arena-kva"), result(fail=1)]), TABLE)
                self.assertFalse(waived, message)
                self.assertIn("video-arena-kva", message)

    def test_timeout_or_error_on_a_known_row_name_is_still_a_failing_row_of_that_name(self):
        waived, _ = JUDGE("pad2", "\n".join(PASSES + [row("TIMEOUT", "cpus-8-online"), result(timeout=1)]), TABLE)
        self.assertFalse(waived)

    def test_the_waivers_are_per_unit(self):
        waived, message = JUDGE("pad1", "\n".join(PASSES + KNOWN3 + [result(fail=3)]), TABLE)
        self.assertFalse(waived)
        self.assertIn("pad1", message)

    def test_no_result_line_blocks(self):
        self.assertFalse(JUDGE("pad2", "\n".join(PASSES + KNOWN3), TABLE)[0])

    def test_a_stop_blocks(self):
        self.assertFalse(JUDGE("pad2", "\n".join(KNOWN3 + ["STOP: no ssh to pad2", result(fail=3)]), TABLE)[0])

    def test_counts_must_match_the_rows_read(self):
        waived, message = JUDGE("pad2", "\n".join(PASSES + KNOWN3 + [result(fail=4)]), TABLE)
        self.assertFalse(waived)
        self.assertIn("counts", message)

    def test_a_failed_run_without_failing_rows_blocks(self):
        self.assertFalse(JUDGE("pad2", "\n".join(PASSES + [result()]), TABLE)[0])


class Cli(unittest.TestCase):
    def run_tool(self, unit, text):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "regress1.out"
            path.write_text(text)
            return subprocess.run([sys.executable, str(TOOL), unit, str(path)], capture_output=True, text=True)

    def test_exit_codes(self):
        ok = self.run_tool("pad2", "\n".join(PASSES + KNOWN3 + [result(fail=3)]))
        self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
        self.assertTrue(ok.stdout.startswith("VERIFY-WAIVED pad2"))
        bad = self.run_tool("pad1", "\n".join(PASSES + KNOWN3 + [result(fail=3)]))
        self.assertEqual(bad.returncode, 1)
        self.assertTrue(bad.stdout.startswith("VERIFY-NOT-WAIVED"))

    def test_unreadable_output_blocks(self):
        result_ = subprocess.run([sys.executable, str(TOOL), "pad2", "/nonexistent/regress1.out"], capture_output=True, text=True)
        self.assertEqual(result_.returncode, 1)


class Derive(unittest.TestCase):
    def test_the_installer_rewrite_calls_the_waiver_check_and_is_idempotent(self):
        source = DERIVE.read_text()
        self.assertIn("VERIFY_WAIVER_HOOK", source)
        ns = runpy.run_path(str(DERIVE), run_name="not_main")
        old = ns["REGRESS1_LINE"]
        once = ns["with_verify_waivers"](f"  (cd \"$S\" && x --out \"$LOGD/regress1\"{old}\n")
        self.assertIn("tooling/regress/verify-waivers.py \"$PAD\" \"$LOGD/regress1.out\") || rc=1", once)
        self.assertEqual(ns["with_verify_waivers"](once), once)


if __name__ == "__main__":
    unittest.main()
