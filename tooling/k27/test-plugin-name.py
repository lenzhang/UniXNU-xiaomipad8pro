#!/usr/bin/env python3
"""Test (a): one ABI header drives the kernel personality and bundle selector."""
import importlib.util
import json
import plistlib
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
HEADER = ROOT / 'package/PianoA830/adreno830/NativeAdrenoABI.h'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


plugin = load('plugin_name', HERE / 'plugin-name.py')
abi_check = load('check_gpu_abi_match', HERE / 'check-gpu-abi-match.py')


def abi5_header():
    return subprocess.check_output(['git', '-C', str(ROOT), 'show',
                                    '8be477768:package/PianoA830/adreno830/NativeAdrenoABI.h'], text=True)


class PluginNameTest(unittest.TestCase):
    def test_abi5_and_abi6_derivation(self):
        self.assertEqual(plugin.definition(HEADER)[:2], (6, 'NativeAdrenoMetal6'))
        with tempfile.TemporaryDirectory() as tmp:
            old = Path(tmp) / 'NativeAdrenoABI.h'
            old.write_text(abi5_header())
            self.assertEqual(plugin.definition(old)[:2], (5, 'NativeAdrenoMetal'))
            self.assertEqual(subprocess.check_output(['python3', str(HERE / 'plugin-name.py'), '--header', str(old),
                                                      '--bundle'], text=True).strip(), 'NativeAdrenoMetal.bundle')
        self.assertEqual(subprocess.check_output(['python3', str(HERE / 'plugin-name.py'), '--header', str(HEADER),
                                                  '--bundle'], text=True).strip(), 'NativeAdrenoMetal6.bundle')

    def test_tiny_c_and_cpp_translation_units(self):
        source = r'''#include "NativeAdrenoABI.h"
#ifdef __cplusplus
static_assert(NativeAdrenoAbiVersion == NATIVE_ADRENO_ABI_VERSION, "enum");
#else
_Static_assert(NativeAdrenoAbiVersion == NATIVE_ADRENO_ABI_VERSION, "enum");
#endif
const char *names[] = {NATIVE_ADRENO_PLUGIN_NAME, NATIVE_ADRENO_PLUGIN_CLASS_NAME, NativeAdrenoAbiMarker};
'''
        with tempfile.TemporaryDirectory() as tmp:
            tu = Path(tmp) / 'abi.cpp'
            tu.write_text(source)
            for compiler, language in (('clang', 'c'), ('clang++', 'c++')):
                subprocess.run([compiler, '-x', language, '-fsyntax-only', '-I', str(HEADER.parent), str(tu)], check=True)

    def test_generated_json_matches_header_and_refuses_drift(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'PianoA830.json'
            abi, name = plugin.render_json(HEADER, HERE / 'kext/PianoA830.json', out, Path(tmp) / 'out')
            entry = json.loads(out.read_text())['personalities']['AGXAccelerator']
            self.assertEqual((abi, entry['MetalPluginName'], entry['MetalPluginClassName']),
                             (6, 'NativeAdrenoMetal6', 'NativeAdrenoMetalDevice'))
            self.assertEqual(plugin.check_json(HEADER, out), (6, name))
            entry['MetalPluginName'] = 'NativeAdrenoMetal'
            document = json.loads(out.read_text())
            document['personalities']['AGXAccelerator'] = entry
            out.write_text(json.dumps(document))
            with self.assertRaises(ValueError):
                plugin.check_json(HEADER, out)
            old = Path(tmp) / 'NativeAdrenoABI.h'
            old.write_text(abi5_header())
            self.assertEqual(plugin.render_json(old, HERE / 'kext/PianoA830.json', out, Path(tmp) / 'out'),
                             (5, 'NativeAdrenoMetal'))

    def test_fixture_bundle_and_kc_agree(self):
        with tempfile.TemporaryDirectory() as tmp:
            bundle = Path(tmp) / 'NativeAdrenoMetal6.bundle'
            macos = bundle / 'Contents/MacOS'
            macos.mkdir(parents=True)
            executable = macos / 'NativeAdrenoMetal'
            direct = macos / 'libpiano_a830_direct.dylib'
            executable.write_bytes(b'fixture\0piano-a830-uc-abi=6\0')
            direct.write_bytes(b'fixture\0piano-a830-uc-abi=6\0')
            (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': executable.name}))
            kc = Path(tmp) / 'KC.bin'
            kc.write_bytes(b'NativeAdrenoMetal6\0piano-a830-uc-abi=6\0')
            abi, name, _, marker = plugin.definition(HEADER)
            self.assertEqual(bundle.name, name + '.bundle')
            info = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
            self.assertTrue((macos / info['CFBundleExecutable']).is_file())
            self.assertIn(marker.encode(), executable.read_bytes())
            self.assertIn(name.encode(), kc.read_bytes())
            self.assertEqual(abi_check.run(kc, bundle, quiet=True)[0], abi)
            self.assertEqual(plugin.kc_definition(kc)[:2], (6, 'NativeAdrenoMetal6'))
            kc.write_bytes(b'NativeAdrenoMetal\0piano-a830-uc-abi=6\0')
            with self.assertRaisesRegex(ValueError, 'does not carry'):
                plugin.kc_definition(kc)

    def test_kernel_consumers_and_frameworks_probe(self):
        start = (ROOT / 'package/PianoA830/adreno830/Adreno830Start.cpp').read_text()
        board = (ROOT / 'package/PianoA830/board/PianoA830.cpp').read_text()
        patch = (ROOT / 'patches/k27/0074-k27-gpu-addon-app-cryptex-view.patch').read_text()
        self.assertIn('setProperty("MetalPluginName",NATIVE_ADRENO_PLUGIN_NAME)', start)
        self.assertIn('setProperty("MetalPluginClassName",NATIVE_ADRENO_PLUGIN_CLASS_NAME)', start)
        self.assertIn('NATIVE_ADRENO_PLUGIN_NAME,', board)
        self.assertIn('/Frameworks/NativeAdrenoMetal6.bundle/Contents/Info.plist', patch)
        self.assertNotIn('/Extensions/NativeAdrenoMetal.bundle/Contents/Info.plist', patch)


if __name__ == '__main__':
    unittest.main()
