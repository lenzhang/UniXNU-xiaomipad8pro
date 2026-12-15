#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""classify-verify.py on verify log folders shaped like the 12-15 installs (pad1 S36p38, pad2 S36p37)."""
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / "classify-verify.py"
CLASSIFY = runpy.run_path(str(TOOL))["classify"]

BANNER = "ssh exit 255: Connection timed out during banner exchange"
NO_DEST = "ssh exit 69: No SSH destination ready for pad1"
JUDGE = "memsize 16198574080 (>= 16198574080) PASS; cpus 8 PASS; pil word7 low byte 1f PASS; stage 0x71 = 30 PASS; pon entries 39 PASS\n"
COLD = "cold-reboot-ssh PASS: new boot 7B9FF942 answered ssh 49 s after the reboot\n"


def row(status, name, detail):
    return f"{status:<7} {name:<30} row new 2026-12-10: {detail}"


def result(passed=True):
    return f"RESULT {'PASS' if passed else 'FAIL'} (PASS=4 FAIL=0 SKIP=0 TIMEOUT=0 ERROR=0; 4 attended rows not run; TSV x)"


# pad1 12-15 12:21-12:25: three rows lost in transport, then the closing need read did not answer (STOP, no RESULT)
PAD1_R1 = "\n".join([
    "12:21:21 Discovered pad1 SSH at leo@fe80::1%en8",
    row("PASS", "cpus-8-online", "8 | 8"),
    row("ERROR", "memplan-pil-gate-adopted", NO_DEST),
    row("PASS", "prexnu-stage-byte-handoff", "sdam 0x7100 0x40..0xbf: 80 bytes read"),
    row("ERROR", "pon-history-snapshot", BANNER),
    row("ERROR", "memplan-top-headroom-2mib", NO_DEST),
    "STOP: the tablet did not answer the need read (exit 69): 'No SSH destination ready for pad1'"])
PAD1_R2 = "\n".join([row("PASS", "memplan-pil-gate-adopted", "| |"), row("PASS", "prexnu-stage-byte-handoff", "sdam"),
                     row("PASS", "pon-history-snapshot", "pon-history-v1: begin"), result()])


class ClassifyTests(unittest.TestCase):
    def setUp(self):
        self.logd = Path(tempfile.mkdtemp(prefix="verify-class-"))
        self.addCleanup(shutil.rmtree, self.logd, True)
        for name, text in (("judge-boot1.txt", JUDGE), ("judge-boot2.txt", JUDGE), ("cold-reboot.txt", COLD)):
            (self.logd / name).write_text(text)

    def put(self, name, text):
        (self.logd / name).write_text(text + "\n")

    def test_pad1_shape_needs_the_row_regress2_never_read_then_is_test_env(self):
        self.put("regress1.out", PAD1_R1)
        self.put("regress2.out", PAD1_R2)
        kind, why, rerun = CLASSIFY(self.logd)
        self.assertEqual((kind, rerun), ("review", ["memplan-top-headroom-2mib"]))
        self.assertIn("not passed in a later run: memplan-top-headroom-2mib", why)
        self.put("regress3.out", "\n".join([row("PASS", "memplan-top-headroom-2mib", "window-end"), result()]))
        kind, why, rerun = CLASSIFY(self.logd)
        self.assertEqual((kind, rerun), ("test/env", []), why)
        self.assertIn("3 regress1 row(s) lost in ssh transport", why)
        self.assertIn("stopped on an unanswered need read", why)

    def test_pad2_shape_one_banner_row_passed_in_regress2_is_test_env(self):
        self.put("regress1.out", "\n".join([row("PASS", "cpus-8-online", "8 | 8"), row("ERROR", "pon-history-snapshot", BANNER),
                                            result(False)]))
        self.put("regress2.out", PAD1_R2)
        out = subprocess.run([sys.executable, str(TOOL), str(self.logd)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertTrue(out.stdout.startswith("VERIFY-CLASS test/env: 1 regress1 row(s) lost in ssh transport (pon-history-snapshot)"))

    def test_a_row_that_answered_and_failed_is_never_test_env(self):
        self.put("regress1.out", "\n".join([row("FAIL", "pon-history-snapshot", "no line matches"), result(False)]))
        self.put("regress2.out", PAD1_R2)
        kind, why, _ = CLASSIFY(self.logd)
        self.assertEqual(kind, "review")
        self.assertIn("answered and failed: pon-history-snapshot (FAIL)", why)

    def test_a_timeout_or_a_refused_sudo_is_an_answer_not_transport(self):
        self.put("regress1.out", "\n".join([row("TIMEOUT", "pon-history-snapshot", "no answer in 30 s"),
                                            row("ERROR", "memplan-pil-gate-adopted", "the remote shell did not report (exit 1): "
                                                "'sudo: 1 incorrect password attempt'"), result(False)]))
        self.put("regress2.out", PAD1_R2)
        kind, why, rerun = CLASSIFY(self.logd)
        self.assertEqual((kind, rerun), ("review", []))
        self.assertIn("memplan-pil-gate-adopted (ERROR), pon-history-snapshot (TIMEOUT)", why)

    def test_a_failed_boot_read_cold_reboot_or_later_run_keeps_it_for_review(self):
        self.put("regress1.out", "\n".join([row("ERROR", "pon-history-snapshot", BANNER), result(False)]))
        self.put("regress2.out", PAD1_R2)
        (self.logd / "judge-boot2.txt").write_text(JUDGE.replace("cpus 8 PASS", "cpus 1 FAIL"))
        self.assertIn("judge-boot2.txt FAIL", CLASSIFY(self.logd)[1])
        (self.logd / "judge-boot2.txt").write_text(JUDGE)
        (self.logd / "cold-reboot.txt").write_text("cold-reboot-ssh FAIL: no new boot after 300 s\n")
        self.assertIn("cold reboot FAIL", CLASSIFY(self.logd)[1])
        (self.logd / "cold-reboot.txt").write_text(COLD)
        self.put("regress2.out", PAD1_R2.replace(result(), result(False)))
        kind, why, _ = CLASSIFY(self.logd)
        self.assertEqual(kind, "review")
        self.assertIn("later run regress2 FAIL", why)

    def test_a_clean_verify_is_pass_and_a_cut_off_regress1_is_review(self):
        self.put("regress1.out", "\n".join([row("PASS", "cpus-8-online", "8 | 8"), result()]))
        self.put("regress2.out", PAD1_R2)
        self.assertEqual(CLASSIFY(self.logd)[0], "pass")
        self.put("regress1.out", row("PASS", "cpus-8-online", "8 | 8"))   # killed by its timeout: no RESULT, no STOP
        self.assertEqual(CLASSIFY(self.logd)[:2], ("review", "regress1 ended without a RESULT or a STOP line"))

    def test_aggregate_failure_catches_a_tsv_only_failure_even_after_a_passing_regress2(self):
        self.put("regress2.out", PAD1_R2)
        for row_errors in ([], [row("ERROR", "pon-history-snapshot", BANNER)]):
            with self.subTest(transport_error=bool(row_errors)):
                # boot-same is in the TSV and aggregate counts but has no stdout row.
                summary = result(False).replace("FAIL=0", "FAIL=1").replace("ERROR=0", f"ERROR={len(row_errors)}")
                self.put("regress1.out", "\n".join([row("PASS", "cpus-8-online", "8 | 8"), *row_errors, summary]))
                out = subprocess.run([sys.executable, str(TOOL), str(self.logd)], capture_output=True, text=True)
                self.assertEqual(out.returncode, 1, out.stdout + out.stderr)
                self.assertIn("regress1 RESULT FAIL", out.stdout)

    def test_each_required_stage_must_have_a_judgment(self):
        self.put("regress1.out", result())
        self.put("regress2.out", PAD1_R2)
        self.put("regress3.out", PAD1_R2)   # a later rerun cannot replace the second-boot run
        for name in ("judge-boot1.txt", "judge-boot2.txt", "cold-reboot.txt", "regress2.out"):
            path = self.logd / name
            original = path.read_text()
            path.unlink()
            with self.subTest(stage=name, missing=True):
                out = subprocess.run([sys.executable, str(TOOL), str(self.logd)], capture_output=True, text=True)
                self.assertNotEqual(out.returncode, 0, out.stdout)
                self.assertTrue(out.stdout.startswith("VERIFY-CLASS incomplete:"), out.stdout)
                self.assertIn(name, out.stdout)
            with self.subTest(stage=name, missing=False):
                path.write_text("\n")
                self.assertEqual(CLASSIFY(self.logd)[0], "incomplete")
            path.write_text(original)

    def test_initial_transport_stop_without_verify_stages_is_incomplete(self):
        for path in self.logd.iterdir():
            path.unlink()
        self.put("regress1.out", "STOP: the tablet did not answer the need read (exit 255): 'Connection reset by peer'")
        out = subprocess.run([sys.executable, str(TOOL), str(self.logd)], capture_output=True, text=True)
        self.assertNotEqual(out.returncode, 0, out.stdout)
        self.assertTrue(out.stdout.startswith("VERIFY-CLASS incomplete:"), out.stdout)
        self.assertNotIn("passed", out.stdout)

    def test_the_rerun_list_and_a_missing_folder(self):
        self.put("regress1.out", PAD1_R1)
        self.put("regress2.out", PAD1_R2)
        out = subprocess.run([sys.executable, str(TOOL), str(self.logd), "--rerun"], capture_output=True, text=True)
        self.assertEqual((out.returncode, out.stdout.strip()), (0, "memplan-top-headroom-2mib"))
        out = subprocess.run([sys.executable, str(TOOL), str(self.logd / "none")], capture_output=True, text=True)
        self.assertEqual(out.returncode, 2)
        self.assertIn("VERIFY-CLASS unreadable", out.stdout)


if __name__ == "__main__":
    unittest.main()
