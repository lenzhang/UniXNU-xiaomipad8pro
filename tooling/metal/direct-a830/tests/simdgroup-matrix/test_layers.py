# SPDX-License-Identifier: MIT
import math
from pathlib import Path
import struct
import tempfile
import unittest

from layers import compare, layer


class Layers(unittest.TestCase):
    def test_absolute_limit_uses_tensor_peak(self):
        row = compare([250, 0, -2], [251, -1, -3.25])
        self.assertEqual(row["tolerance"], 1)
        self.assertEqual((row["wrong"], row["first_wrong"]), (1, 2))
        self.assertEqual(row["max_rel_nonzero_finite"], 0.625)

    def test_nonfinite_and_missing(self):
        self.assertEqual(compare([0, 0], [math.inf, math.nan])["wrong"], 2)
        for cpu, got in [([], []), ([1], []), ([math.nan], [1])]:
            with self.assertRaises(ValueError):
                compare(cpu, got)

    def test_match_the_input_before_comparing(self):
        with tempfile.TemporaryDirectory() as tmp:
            ref, run = Path(tmp) / "ref", Path(tmp) / "run"

            def put(root, role, value):
                folder = root / "model" / "dump-layer1"
                folder.mkdir(parents=True, exist_ok=True)
                path = folder / f"{role}.1x1x1.n1.s1.f32"
                path.write_bytes(struct.pack("<f", value))

            put(ref, "in0", 0)
            put(ref, "cpu", 2)
            put(run, "gpu", 2)
            for val in (None, -0.0, 1):
                if val is not None:
                    put(run, "in0", val)
                with self.assertRaises(ValueError):
                    layer(ref, run, "model", 1)
            put(run, "in0", 0)
            self.assertEqual(layer(ref, run, "model", 1)["wrong"], 0)


if __name__ == "__main__":
    unittest.main()
