#!/usr/bin/env python3
"""Test (a): one ABI header drives the kernel personality and bundle selector."""
import importlib.util
import json
import os
import plistlib
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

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
    local, public = '8be477768', '0f3b3b417e489728cc3886bc46320d2cda191dd2'
    rev = local if subprocess.run(['git', '-C', str(ROOT), 'merge-base', '--is-ancestor', local, 'HEAD'],
                                  env=GIT_ENV, stderr=subprocess.DEVNULL).returncode == 0 else public
    return subprocess.check_output(['git', '-C', str(ROOT), 'show',
                                    f'{rev}:package/PianoA830/adreno830/NativeAdrenoABI.h'], env=GIT_ENV, text=True)


def kc_fixture(path, abi, name, plugin_class='NativeAdrenoMetalDevice', macho=False):
    """A KC's prelinked-info plist plus the marker from its executable."""
    entry = {'CFBundleIdentifier': 'com.unixnu.driver.PianoA830',
             'IOKitPersonalities': {'AGXAccelerator': {
                 'MetalPluginName': name, 'MetalPluginClassName': plugin_class}}}
    plist = plistlib.dumps({'_PrelinkInfoDictionary': [entry]})
    suffix = f'\0piano-a830-uc-abi={abi}\0'.encode() + plugin.name_for(abi).encode() + b'\0'
    if not macho:
        path.write_bytes(plist + suffix)
        return path
    header = bytearray(184)
    header[:4] = b'\xcf\xfa\xed\xfe'
    struct.pack_into('<II', header, 16, 1, 152)
    struct.pack_into('<II', header, 32, 0x19, 152)
    header[40:56] = b'__PRELINK_INFO'.ljust(16, b'\0')
    struct.pack_into('<I', header, 96, 1)
    header[104:120] = b'__info\0'.ljust(16, b'\0')
    header[120:136] = b'__PRELINK_INFO'.ljust(16, b'\0')
    struct.pack_into('<Q', header, 144, len(plist))
    struct.pack_into('<I', header, 152, 256)
    path.write_bytes(bytes(header).ljust(256, b'\0') + plist + suffix)
    return path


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
            unknown = Path(tmp) / 'NativeUfs.json'
            unknown.write_text((HERE / 'kext/NativeUfs.json').read_text().replace('@OUT@', '@UNKNOWN@'))
            with self.assertRaisesRegex(ValueError, 'unresolved.*@UNKNOWN@'):
                plugin.render_json(HEADER, unknown, out, Path(tmp) / 'out')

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
            kc = kc_fixture(Path(tmp) / 'KC.bin', 6, 'NativeAdrenoMetal6')
            abi, name, _, marker = plugin.definition(HEADER)
            self.assertEqual(bundle.name, name + '.bundle')
            info = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
            self.assertTrue((macos / info['CFBundleExecutable']).is_file())
            self.assertIn(marker.encode(), executable.read_bytes())
            self.assertEqual(abi_check.run(kc, bundle, quiet=True)[0], abi)
            self.assertEqual(plugin.kc_definition(kc)[:2], (6, 'NativeAdrenoMetal6'))
            kc_fixture(kc, 6, 'NativeAdrenoMetal')
            with self.assertRaisesRegex(ValueError, 'MetalPluginName'):
                plugin.kc_definition(kc)

    def test_finished_kc_requires_exact_personality_at_every_abi(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc = Path(tmp) / 'KC.bin'
            for abi, name in ((5, 'NativeAdrenoMetal'), (6, 'NativeAdrenoMetal6')):
                kc_fixture(kc, abi, name)
                self.assertEqual(plugin.kc_definition(kc)[:2], (abi, name))
                kc_fixture(kc, abi, name, macho=True)
                self.assertEqual(plugin.kc_definition(kc)[:2], (abi, name))
            # The executable/log strings are deliberately right: only the property is wrong.
            for abi, wrong in ((6, '@NATIVE_ADRENO_PLUGIN_NAME@'),
                               (6, 'NativeAdrenoMetal'),
                               (5, 'NativeAdrenoMetal6'),
                               (5, 'NativeAdrenoMetalX')):
                kc_fixture(kc, abi, wrong)
                with self.subTest(abi=abi, wrong=wrong), self.assertRaisesRegex(ValueError, 'MetalPluginName'):
                    plugin.kc_definition(kc)
            kc_fixture(kc, 6, 'NativeAdrenoMetal6', 'WrongClass')
            with self.assertRaisesRegex(ValueError, 'MetalPluginClassName'):
                plugin.kc_definition(kc)

    def test_real_native_image_render_step_resolves_every_kext_json(self):
        renderer = HERE / 'render-native-kexts.py'
        builder = (HERE / 'build-native-image.sh').read_text()
        self.assertIn('render-native-kexts.py --repo "$D" --out-root "$D/out" -- $LIST', builder)
        self.assertIn('plugin-name.py --kc "$KC_OUT" --bundle', builder)
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'out'
            subprocess.run(['python3', str(renderer), '--repo', str(ROOT), '--out-root', str(out),
                            '--list', str(ROOT / 'configs/k27-native-kexts.txt')], check=True)
            descriptors = sorted((out / 'k27/kext').glob('*.json'))
            names = [line.split('#', 1)[0].split()[0] for line in
                     (ROOT / 'configs/k27-native-kexts.txt').read_text().splitlines() if line.split('#', 1)[0].split()]
            self.assertEqual([path.stem for path in descriptors], sorted(names))
            for descriptor in descriptors:
                document = json.loads(descriptor.read_text())
                self.assertNotRegex(descriptor.read_text(), r'@[A-Z][A-Z0-9_]*@', descriptor)
                self.assertEqual(document['objects'], str(out.resolve() / 'native-kexts' / descriptor.stem / 'objects.json'))
            entry = json.loads((out / 'k27/kext/PianoA830.json').read_text())['personalities']['AGXAccelerator']
            self.assertEqual((entry['MetalPluginName'], entry['MetalPluginClassName']),
                             ('NativeAdrenoMetal6', 'NativeAdrenoMetalDevice'))
            bad = out / 'k27/kext/PianoA830.json'
            document = json.loads(bad.read_text())
            document['personalities']['AGXAccelerator']['MetalPluginName'] = '@NATIVE_ADRENO_PLUGIN_NAME@'
            bad.write_text(json.dumps(document))
            with self.assertRaises(ValueError):
                plugin.check_json(HEADER, bad)

    def test_peripheral_bundle_defaults_follow_this_abi6_tree(self):
        stage = (ROOT / 'tooling/userland/stage.py').read_text()
        seed = (ROOT / 'tooling/userland/seed-gpu-addon.py').read_text()
        camera = (ROOT / 'tooling/camera/diagnostic/DiagClient.mm').read_text()
        self.assertIn("os.environ.get('PIANO_GPU_ADDON_NAME', 'NativeAdrenoMetal6')", stage)
        self.assertIn("p.add_argument('--name', default='NativeAdrenoMetal6')", seed)
        self.assertIn('/Library/GPUBundles/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal', camera)

    def test_pack_stager_uses_header_selector(self):
        script = (ROOT / 'tooling/pipeline/bundle.sh').read_text()
        self.assertIn('plugin-name.py --header package/PianoA830/adreno830/NativeAdrenoABI.h --bundle', script)
        self.assertIn('codesign --verify --deep --strict "$B"', script)
        self.assertIn('B=$PACK/$NAME', script)

    def test_kernel_consumers_and_frameworks_probe(self):
        start = (ROOT / 'package/PianoA830/adreno830/Adreno830Start.cpp').read_text()
        board = (ROOT / 'package/PianoA830/board/PianoA830.cpp').read_text()
        patch = (ROOT / 'patches/k27/0074-k27-gpu-addon-cryptex-views.patch').read_text()
        self.assertIn('setProperty("MetalPluginName",NATIVE_ADRENO_PLUGIN_NAME)', start)
        self.assertIn('setProperty("MetalPluginClassName",NATIVE_ADRENO_PLUGIN_CLASS_NAME)', start)
        self.assertIn('NATIVE_ADRENO_PLUGIN_NAME,', board)
        self.assertIn('#define NATIVE_GPU_BUNDLE "/NativeAdrenoMetal6.bundle"', patch)
        self.assertIn('/App/System/Library/Frameworks" NATIVE_GPU_BUNDLE "/Contents/Info.plist', patch)
        self.assertNotIn('/Extensions/NativeAdrenoMetal.bundle/Contents/Info.plist', patch)


if __name__ == '__main__':
    unittest.main()
