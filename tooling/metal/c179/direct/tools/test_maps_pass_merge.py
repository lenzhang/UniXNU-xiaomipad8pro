# SPDX-License-Identifier: MIT
"""Maps render_passes samples from before and during a pan."""

import unittest

from maps_pass_merge import judge


def capture(*samples):
    lines = ["Timestamp               Ty Process[PID:TID]"]
    for merged, last, targets in samples:
        lines.append(f"Df Maps[1:ab] native-metal direct: render_passes merged={merged} end_last={last} "
                     f"end_task=0 end_fence=0 end_reads=0 end_targets={targets} end_refused=0 "
                     "end_closed=0 end_actions=0 store_union_bytes=0")
    return "\n".join(lines) + "\n"


class MapsPassMergeTests(unittest.TestCase):
    def test_single_pass_pan(self):
        # The two startup target changes precede the pan. There is no second encoder to merge.
        log = capture((0, 53, 2), (0, 1348, 2))
        self.assertEqual(judge(log, 1)[0], "INFO")
        self.assertEqual(judge(capture((0, 53, 2), (0, 1348, 3)), 1)[0], "FAIL")

    def test_only_new_merges_count(self):
        self.assertEqual(judge(capture((154, 100, 2), (154, 1683, 3)), 1)[0], "FAIL")
        self.assertEqual(judge(capture((154, 100, 2), (4897, 1683, 2)), 1)[0], "PASS")

    def test_incomparable_samples(self):
        log = capture((0, 53, 2), (0, 1348, 2))
        self.assertEqual(judge(log.replace("Maps[1:", "Maps[2:", 1), 1)[0], "VOID")
        self.assertEqual(judge(log.replace("end_actions=0", "", 1), 1)[0], "VOID")
        self.assertEqual(judge(capture((0, 53, 2), (0, 1, 0)), 1)[0], "VOID")
        self.assertEqual(judge(capture((0, 53, 2)), 1)[0], "VOID")
        self.assertEqual(judge(capture(), 1)[0], "VOID")
        self.assertEqual(judge(capture(), 0)[0], "INFO")


if __name__ == "__main__":
    unittest.main()
