#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the census join CLI with hand-written inputs."""

import subprocess
import sys
import unittest
from pathlib import Path


HERE = Path(__file__).resolve().parent
FIXTURES = HERE / "fixtures" / "census_join"
CENSUSES = ("census-a.txt", "census-b.txt")


class CensusJoinTests(unittest.TestCase):
    def run_join(self, censuses=CENSUSES, *, matrix="matrix.tsv", show_all=False):
        command = [sys.executable, str(HERE / "census_join.py"), "--matrix", str(FIXTURES / matrix)]
        command.extend(str(FIXTURES / census) for census in censuses)
        if show_all:
            command.append("--all")
        return subprocess.run(command, capture_output=True, text=True, timeout=10)

    def rows(self, **options):
        result = self.run_join(**options)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        return [line.split("\t") for line in result.stdout.splitlines()[1:]]

    def test_tsv_header(self):
        result = self.run_join()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[0], "protocol\tselector\tcalls\tstatus\tcallers")

    def test_sums_across_files_and_deduplicates_sorted_callers(self):
        self.assertIn(
            ["MTLRenderCommandEncoder", "drawSample:", "17", "GAP", "<LayerA>,<LayerB>,<LayerC>"],
            self.rows(),
        )

    def test_joins_on_protocol_and_selector(self):
        statuses = {(protocol, selector): status for protocol, selector, _, status, _ in self.rows()}
        self.assertEqual(statuses["MTLRenderCommandEncoder", "drawSample:"], "GAP")
        self.assertEqual(statuses["MTLDevice", "drawSample:"], "unmapped")

    def test_unknown_kind_is_unmapped_even_with_a_matrix_row(self):
        self.assertIn(["?", "drawSample:", "5", "unmapped", "<FutureA>,<FutureB>"], self.rows())

    def test_ignores_non_call_and_malformed_lines(self):
        self.assertEqual(
            {selector for _, selector, _, _, _ in self.rows()},
            {"drawSample:", "makeSample", "clearSample"},
        )

    def test_sorts_by_count_then_protocol_then_selector(self):
        self.assertEqual(
            [row[:3] for row in self.rows()],
            [
                ["MTLRenderCommandEncoder", "drawSample:", "17"],
                ["?", "drawSample:", "5"],
                ["MTLDevice", "drawSample:", "5"],
                ["MTLDevice", "makeSample", "5"],
                ["MTLRenderCommandEncoder", "clearSample", "5"],
            ],
        )

    def test_excludes_ok_rows_by_default(self):
        rows = self.rows()
        self.assertEqual({row[3] for row in rows}, {"GAP", "unmapped"})
        self.assertEqual(len(rows), 5)

    def test_all_includes_empty_gap_and_direct_only_rows(self):
        rows = self.rows(show_all=True)
        self.assertEqual(
            rows[:2],
            [
                ["MTLDevice", "presentSample", "21", "ok", "<DeviceOwner>"],
                ["MTLCommandQueue", "submitSample", "20", "ok", "<QueueOwner>"],
            ],
        )
        self.assertEqual(rows[2:], self.rows())

    def test_bad_header_exits_two_with_a_message(self):
        result = self.run_join(matrix="matrix-bad.tsv")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertIn("matrix header missing columns: gap", result.stderr)

    def test_maps_each_known_kind(self):
        self.assertEqual(
            {selector: protocol for protocol, selector, _, _, _ in self.rows(censuses=("census-kinds.txt",))},
            {
                "byCommandBuffer": "MTLCommandBuffer",
                "byRenderEncoder": "MTLRenderCommandEncoder",
                "byComputeEncoder": "MTLComputeCommandEncoder",
                "byBlitEncoder": "MTLBlitCommandEncoder",
                "byDevice": "MTLDevice",
                "byQueue": "MTLCommandQueue",
                "byTexture": "MTLTexture",
                "byBuffer": "MTLBuffer",
                "byLibrary": "MTLLibrary",
                "byFunction": "MTLFunction",
                "byEvent": "MTLSharedEvent",
                "byHeap": "MTLHeap",
                "byPipeline": "MTLRenderPipelineState",
            },
        )


if __name__ == "__main__":
    unittest.main()
