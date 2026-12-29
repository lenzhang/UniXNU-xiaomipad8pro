#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Graph port contract exercised only through the in-process fake transport."""
import tempfile
import unittest

import test_anecore


class GraphSurfaces(unittest.TestCase):
    # Reuse the simulation and disposable two-output store, without inheriting
    # or rerunning the unrelated request tests.
    setUpClass = classmethod(test_anecore.Core.setUpClass.__func__)
    tearDownClass = classmethod(test_anecore.Core.tearDownClass.__func__)
    layout = test_anecore.Core.layout
    sim = test_anecore.Core.sim
    read = test_anecore.Core.read

    @staticmethod
    def wide(net):
        net.net["x"].update(BatchSize=2, InputDepth=3, InputDepthStride=192, InputBatchStride=1152)
        for name in net.net["Outputs"]:
            net.net[name].update(OutputDepthStride=192, OutputBatchStride=1152)

    def test_all_planes(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, extra=self.wide)
            x = [i / 4 - 3 for i in range(2 * 2 * 3 * 3 * 4)]
            log = self.sim(d, cid, "ok", x)
            self.assertIn("request status=0x0", log)
            self.assertEqual(self.read(d, 0, len(x)), [2*v for v in x])
            self.assertEqual(self.read(d, 1, len(x)), [v+1 for v in x])

    def test_short_last_plane(self):
        with tempfile.TemporaryDirectory() as d:
            cid = self.layout(d, extra=self.wide)
            log = self.sim(d, cid, "short-surface", [1.] * 144)
            self.assertIn("surfaces still_mapped=0 outputs_untouched=2 of 2", log)

    def test_unrepresentable_pitches(self):
        for key, value in (("InputBatchStride", 1248), ("InputDepthStride", 384),
                           ("InputPlaneStride", 1 << 62), ("InputRowStride", 1 << 62),
                           ("OutputBatchStride", 1728), ("OutputPlaneStride", 1 << 62)):
            with self.subTest(key=key), tempfile.TemporaryDirectory() as d:
                def changed(net):
                    self.wide(net)
                    net.net["x" if key.startswith("Input") else "out_9@output"][key] = value

                cid = self.layout(d, extra=changed)
                self.assertIn("no usable surface strides", self.sim(d, cid, "ok"))


if __name__ == "__main__":
    unittest.main()
