#!/usr/bin/env python3
"""Host test of check-gpu-abi-match.py: the synthetic pairs (a v3 pair passes; the KG-d1 shape, a v3 KC on a v2 Turnip, is refused; a
missing bridge runtime, a disagreeing marker, a v2 KC on a v3 Turnip and a disagreeing header are refused; an unreadable dylib is
reported as such), and the header of this checkout (NativeAdrenoAbiVersion equals its marker, one definition of each). With
GPU_ABI_LEGACY_KC and GPU_ABI_LEGACY_NAM set (a v3 KC and a v2 NativeAdrenoMetal.bundle, e.g. the KG-d1 pair) the real pair is
checked too and must be refused."""
import importlib.util
import os
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('check_gpu_abi_match', HERE / 'check-gpu-abi-match.py')
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
HEADER = HERE.parent.parent / 'package/PianoA830/adreno830/NativeAdrenoABI.h'


class Test(unittest.TestCase):
    def test_self_test(self):
        self.assertEqual(mod.self_test(), 0)

    def test_header_marker_matches_enum(self):
        enum, marker = mod.header_versions(HEADER)
        self.assertEqual(enum, marker)
        self.assertEqual(HEADER.read_text().count('piano-a830-uc-abi='), 1)

    def test_legacy_pair_is_refused(self):
        kc, nam = os.environ.get('GPU_ABI_LEGACY_KC'), os.environ.get('GPU_ABI_LEGACY_NAM')
        if not (kc and nam):
            self.skipTest('GPU_ABI_LEGACY_KC / GPU_ABI_LEGACY_NAM not set')
        with self.assertRaises(mod.Refused):
            mod.run(kc, nam, quiet=True)


if __name__ == '__main__':
    unittest.main()
