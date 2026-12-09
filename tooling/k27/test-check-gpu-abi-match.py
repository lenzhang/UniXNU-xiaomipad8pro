#!/usr/bin/env python3
"""Host test of check-gpu-abi-match.py: the synthetic pairs (a v3 pair passes; the KG-d1 shape, a v3 KC on a v2 Turnip, is refused; a
missing optional bridge runtime uses the Metal fallback, while a disagreeing marker, a v2-only bridge, a v2 KC on a v3 Turnip and a
disagreeing header are refused; an unreadable dylib is reported as such), and the header of this checkout (NativeAdrenoAbiVersion equals
its marker, one definition of each). Minimal fixtures from the real r5u9z KC and installed c462 NAM pin the known-good v3 pair without a
purgeable bridge export. With GPU_ABI_LEGACY_KC and GPU_ABI_LEGACY_NAM set (a v3 KC and a v2 NativeAdrenoMetal.bundle, e.g. the KG-d1
pair) the real legacy pair is checked too and must be refused."""
import importlib.util
import os
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('check_gpu_abi_match', HERE / 'check-gpu-abi-match.py')
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
HEADER = HERE.parent.parent / 'package/PianoA830/adreno830/NativeAdrenoABI.h'

# Minimal fixtures extracted from the installed, known-good r5u9z/c462 pair.
# KC 029206c31637767bbdaabf45520b4191d65830c23b9f1e938de8b10957555e42, offset 0x3c87f8.
KC_V3 = bytes.fromhex('30320000000000007069616e6f2d613833302d75632d6162693d330000000000000000003d000000')
# Turnip 8b90873b15cb4b4d3d6fd8eb1a4c5b8669913c0ada7bbb0cd04925e0882e9ae5:
# dw_open_connection's Query test at 0x131bd4 and its ABI marker at 0x5d9fb8.
TURNIP_V3 = bytes.fromhex(
    '1f0d00710018407ae85880520800bc72'
    '02000000000000007069616e6f2d613833302d75632d6162693d3300000000004c4e544e00720000'
)
# The c462 bridge (c462d462a5648ac0b6793a23a0b64f908207f68298a04d098c39e537813597ba)
# has no _nmb_piano_purgeable_abi_N export; its Mach-O header stands in for that empty export set.
C462_BRIDGE = bytes.fromhex(
    'cffaedfe0c000001020000800800000018000000101100008580810000000000'
    '19000000580400005f5f54455854000000000000000000000000000000000000'
)


def r5u9z_c462_pair(directory):
    kc, dylib, exe = (Path(directory) / name for name in ('kc.bin', 'libvulkan_freedreno.dylib', 'NativeAdrenoMetal'))
    kc.write_bytes(KC_V3)
    dylib.write_bytes(TURNIP_V3)
    exe.write_bytes(C462_BRIDGE)
    return kc, dylib, exe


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

    def test_r5u9z_c462_known_good_pair(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc, dylib, exe = r5u9z_c462_pair(tmp)
            self.assertEqual(mod.check(kc, dylib, exe), 3)

    def test_v2_only_bridge_is_refused_for_v3_pair(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc, dylib, exe = r5u9z_c462_pair(tmp)
            exe.write_bytes(b'_nmb_piano_purgeable_abi_2\0')
            with self.assertRaises(mod.Refused):
                mod.check(kc, dylib, exe)


if __name__ == '__main__':
    unittest.main()
