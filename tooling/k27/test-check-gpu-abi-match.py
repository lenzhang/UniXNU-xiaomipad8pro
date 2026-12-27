#!/usr/bin/env python3
"""Host test of check-gpu-abi-match.py: the synthetic pairs (a v3 pair passes; the KG-d1 shape, a v3 KC on a v2 Turnip, is refused; a
missing optional bridge runtime uses the Metal fallback, while a disagreeing marker, a v2-only bridge, a v2 KC on a v3 Turnip and a
disagreeing header are refused; an unreadable dylib is reported as such), and the header of this checkout (NativeAdrenoAbiVersion equals
its marker, one definition of each). Minimal fixtures from the real r5u9z KC and installed c462 NAM pin the known-good v3 pair without a
purgeable bridge export. With GPU_ABI_LEGACY_KC and GPU_ABI_LEGACY_NAM set (a v3 KC and a v2 NativeAdrenoMetal.bundle, e.g. the KG-d1
pair) the real legacy pair is checked too and must be refused."""
import importlib.util
import hashlib
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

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


def signed_fixture(marker, salt=b''):
    """A minimal thin Mach-O with a SHA-256 CodeDirectory and an ABI marker."""
    code_directory = bytearray(64)
    struct.pack_into('>II', code_directory, 0, 0xfade0c02, len(code_directory))
    code_directory[37] = 2
    code_directory[40:48] = hashlib.sha256(marker + salt).digest()[:8]
    cdhash = hashlib.sha256(code_directory).digest()[:20]
    superblob = struct.pack('>IIIII', 0xfade0cc0, 20 + len(code_directory), 1, 0, 20) + code_directory
    marker = marker + b'\0'
    header = bytearray(32)
    header[:4] = b'\xcf\xfa\xed\xfe'
    struct.pack_into('<I', header, 16, 1)
    command = struct.pack('<IIII', 0x1d, 16, 48 + len(marker), len(superblob))
    return bytes(header) + command + marker + superblob, cdhash


def trust_cache(hashes):
    entries = b''.join(h + b'\x02\0\0\0' for h in sorted(hashes))
    module = struct.pack('<I16sI', 2, bytes(16), len(hashes)) + entries
    return struct.pack('<II', 1, 8) + module


PLUGIN_NEED = b'\0piano-a830-needs-scanout=1\0'
KC_SCANOUT = b'\0native-adreno-scanout\0'


def tablet_folder(directory, need=b'', flat=False):
    """What the RAM-boot runner copies from a tablet: the executable, the Direct dylib and Info.plist, nothing else."""
    bundle = Path(directory) / 'NativeAdrenoMetal6.bundle'
    shutil.rmtree(bundle, ignore_errors=True)
    macos = bundle if flat else bundle / 'Contents/MacOS'
    macos.mkdir(parents=True)
    (macos / 'NativeAdrenoMetal').write_bytes(b'x\0piano-a830-uc-abi=6\0' + need)
    (macos / 'libpiano_a830_direct.dylib').write_bytes(b'x\0piano-a830-uc-abi=6\0')
    (macos if flat else bundle / 'Contents').joinpath('Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'NativeAdrenoMetal'}))
    return bundle


def named_kc(path, abi=6, name=None, extra=b''):
    name = name or mod.PLUGIN_NAME.name_for(abi)
    entry = {'CFBundleIdentifier': 'com.unixnu.driver.PianoA830',
             'IOKitPersonalities': {'AGXAccelerator': {
                 'MetalPluginName': name, 'MetalPluginClassName': 'NativeAdrenoMetalDevice'}}}
    path.write_bytes(plistlib.dumps({'_PrelinkInfoDictionary': [entry]}) +
                     f'\0piano-a830-uc-abi={abi}\0'.encode() + mod.PLUGIN_NAME.name_for(abi).encode() + b'\0' + extra)
    return path


class Test(unittest.TestCase):
    def test_self_test(self):
        self.assertEqual(mod.self_test(), 0)

    def test_header_marker_matches_enum(self):
        enum, marker = mod.header_versions(HEADER)
        self.assertEqual(enum, marker)
        self.assertEqual(HEADER.read_text().count('static const char NativeAdrenoAbiMarker'), 1)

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

    def test_abi6_rejects_the_abi5_bundle_name(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc = named_kc(Path(tmp) / 'kc.bin')
            bundle = Path(tmp) / 'NativeAdrenoMetal.bundle'
            (bundle / 'Contents/MacOS').mkdir(parents=True)
            with self.assertRaisesRegex(mod.Refused, 'PLUGIN NAME MISMATCH'):
                mod.run(kc, bundle, quiet=True)

    def test_bundle_cdhashes_must_be_in_the_new_trust_cache(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc = named_kc(Path(tmp) / 'kc.bin')
            bundle = Path(tmp) / 'NativeAdrenoMetal6.bundle'
            macos = bundle / 'Contents/MacOS'
            macos.mkdir(parents=True)
            plugin, plugin_hash = signed_fixture(b'piano-a830-uc-abi=6')
            direct, direct_hash = signed_fixture(b'piano-a830-uc-abi=6', b'direct')
            (macos / 'NativeAdrenoMetal').write_bytes(plugin)
            (macos / 'libpiano_a830_direct.dylib').write_bytes(direct)
            trust = Path(tmp) / 'kernel.macho.trustcache'
            trust.write_bytes(trust_cache({plugin_hash}))
            with self.assertRaisesRegex(mod.Refused, 'PLUGIN TRUST MISMATCH'):
                mod.run(kc, bundle, trust_cache=trust, quiet=True)
            trust.write_bytes(trust_cache({plugin_hash, direct_hash}))
            self.assertEqual(mod.run(kc, bundle, trust_cache=trust, quiet=True)[0], 6)

    def test_scanout_pair(self):
        with tempfile.TemporaryDirectory() as tmp:
            old, new = named_kc(Path(tmp) / 'old.bin'), named_kc(Path(tmp) / 'new.bin', extra=KC_SCANOUT)
            for flat in (False, True):
                for need, kc, refused in ((PLUGIN_NEED, old, True), (PLUGIN_NEED, new, False), (b'', new, False), (b'', old, False)):
                    with self.subTest(flat=flat, need=bool(need), kc=kc.name):
                        bundle = tablet_folder(tmp, need, flat)
                        run = subprocess.run([sys.executable, str(HERE / 'check-gpu-abi-match.py'), '--kc', str(kc), '--nam', str(bundle)],
                                             capture_output=True, text=True, check=False)
                        self.assertEqual(run.returncode, int(refused), run.stdout + run.stderr)
                        if refused:       # the line names both sides
                            for part in ('REFUSED', 'NativeAdrenoMetal6.bundle', 'piano-a830-needs-scanout=1', str(kc), 'native-adreno-scanout'):
                                self.assertIn(part, run.stderr)

    def test_scanout_needs_the_whole_kernel_string(self):
        with tempfile.TemporaryDirectory() as tmp:
            bundle = tablet_folder(tmp, PLUGIN_NEED)
            for near in (b'\0native-adreno-scanout-x\0', b'\0not-native-adreno-scanout\0', b'\0native-adreno-scanout', b'\0native-adreno-scan\0'):
                kc = named_kc(Path(tmp) / 'kc.bin', extra=near)
                with self.subTest(near=near), self.assertRaisesRegex(mod.Refused, 'SCANOUT MISMATCH'):
                    mod.run(kc, bundle, quiet=True)
            kc = named_kc(Path(tmp) / 'kc.bin', extra=KC_SCANOUT)
            bundle = tablet_folder(tmp, PLUGIN_NEED.replace(b'=1', b'=2'))
            with self.assertRaisesRegex(mod.Refused, 'knows only 1'):
                mod.run(kc, bundle, quiet=True)

    def test_scanout_marker_of_a_built_plugin(self):
        with tempfile.TemporaryDirectory() as tmp:
            bundle = tablet_folder(tmp, PLUGIN_NEED)
            self.assertEqual(mod.main(['--built-plugin', str(bundle)]), 0)
            dylib = bundle / 'Contents/MacOS/libpiano_a830_direct.dylib'
            dylib.write_bytes(dylib.read_bytes() + PLUGIN_NEED)
            self.assertEqual(mod.main(['--built-plugin', str(bundle)]), 1)
            self.assertEqual(mod.main(['--built-plugin', str(tablet_folder(tmp))]), 1)
            self.assertEqual(mod.main(['--built-plugin', str(Path(tmp) / 'absent')]), 1)
        sources = subprocess.run(['git', '-C', str(HERE), 'grep', '-l', 'piano-a830-needs-scanout=1', '--', ':/tooling/metal', ':/package'],
                                 env=GIT_ENV, capture_output=True, text=True, check=False)
        if sources.returncode == 0:       # beside the request, in no other source
            self.assertEqual(sources.stdout.split(), ['../metal/c179/direct/DirectCommands.inc'])
        built = os.environ.get('GPU_ABI_BUILT_PLUGIN')
        if built:
            mod.check_built_plugin(built)

    def test_unmarked_legacy_kc_keeps_exact_personality_check(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc = named_kc(Path(tmp) / 'kc.bin', abi=3)
            kc.write_bytes(kc.read_bytes().replace(b'piano-a830-uc-abi=3', b'owned-parked'))
            bundle = Path(tmp) / 'NativeAdrenoMetal.bundle'
            macos = bundle / 'Contents/MacOS'
            macos.mkdir(parents=True)
            for name in ('NativeAdrenoMetal', 'libpiano_a830_direct.dylib'):
                (macos / name).write_bytes(b'fixture\0piano-a830-uc-abi=3\0')
            self.assertEqual(mod.run(kc, bundle, quiet=True)[0], 3)
            kc.write_bytes(kc.read_bytes().replace(b'NativeAdrenoMetal', b'NativeAdrenoMetalX'))
            with self.assertRaisesRegex(mod.Refused, 'MetalPluginName'):
                mod.run(kc, bundle, quiet=True)

    def test_trust_check_is_self_contained_in_the_sealed_scripts_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            scripts = work / 'scripts'
            scripts.mkdir()
            for name in ('check-gpu-abi-match.py', 'plugin-name.py'):
                shutil.copy2(HERE / name, scripts / name)
            kc = named_kc(work / 'kc.bin')
            bundle = work / 'NativeAdrenoMetal6.bundle'
            macos = bundle / 'Contents/MacOS'
            macos.mkdir(parents=True)
            hashes = set()
            for name, salt in (('NativeAdrenoMetal', b'plugin'), ('libpiano_a830_direct.dylib', b'direct')):
                data, cdhash = signed_fixture(b'piano-a830-uc-abi=6', salt)
                (macos / name).write_bytes(data)
                hashes.add(cdhash)
            trust = work / 'trust.bin'
            trust.write_bytes(trust_cache(hashes))
            result = subprocess.run([sys.executable, str(scripts / 'check-gpu-abi-match.py'), '--kc', str(kc),
                                     '--nam', str(bundle), '--trust-cache', str(trust), '--quiet'],
                                    capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_fat_bundle_requires_every_slice_cdhash(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc = named_kc(Path(tmp) / 'kc.bin')
            bundle = Path(tmp) / 'NativeAdrenoMetal6.bundle'
            macos = bundle / 'Contents/MacOS'
            macos.mkdir(parents=True)
            first, first_hash = signed_fixture(b'piano-a830-uc-abi=6', b'first')
            second, second_hash = signed_fixture(b'piano-a830-uc-abi=6', b'second')
            off1, off2 = 256, 256 + len(first)
            fat = (struct.pack('>II', 0xcafebabe, 2) +
                   struct.pack('>IIIII', 0x0100000c, 0, off1, len(first), 0) +
                   struct.pack('>IIIII', 0x0100000c, 0, off2, len(second), 0))
            fat = fat.ljust(off1, b'\0') + first + second
            (macos / 'NativeAdrenoMetal').write_bytes(fat)
            direct, direct_hash = signed_fixture(b'piano-a830-uc-abi=6', b'direct')
            (macos / 'libpiano_a830_direct.dylib').write_bytes(direct)
            trust = Path(tmp) / 'trust.bin'
            trust.write_bytes(trust_cache({first_hash, direct_hash}))
            with self.assertRaisesRegex(mod.Refused, 'PLUGIN TRUST MISMATCH'):
                mod.run(kc, bundle, trust_cache=trust, quiet=True)
            trust.write_bytes(trust_cache({first_hash, second_hash, direct_hash}))
            self.assertEqual(mod.run(kc, bundle, trust_cache=trust, quiet=True)[0], 6)
            (macos / 'NativeAdrenoMetal').write_bytes(first[:32])
            with self.assertRaises(mod.Unreadable):
                mod.run(kc, bundle, trust_cache=trust, quiet=True)


if __name__ == '__main__':
    unittest.main()
