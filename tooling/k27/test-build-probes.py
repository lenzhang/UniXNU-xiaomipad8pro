#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build probes have three outcomes (tooling/k27/probe.sh): present, absent, and "could not decide", which ends the build.

Each test runs the real build script in a scratch repository whose other files are links to this one. The compilers and the other
Python tools are stand-ins that record what they were asked for; the probe itself is the real one. For every probe: a healthy
environment picks the branch the input has, genuine absence still picks "absent", and a broken tool or unreadable input exits
non-zero without the product. BUILD_PROBES_REPO=DIR runs the same tests on another checkout.
"""
import concurrent.futures
import hashlib
import importlib.util
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(os.environ.get('BUILD_PROBES_REPO') or Path(__file__).resolve().parents[2]).resolve()
UNDECIDED = 'could not decide'
HOLD = '_piano_cpuidle_latency_hold'
USB_LOG = ('_piano_usb_log_select', '_piano_usb_wake_generation')
LAYOUT = ('__ZN9IOSurface7isTiledEv', '__ZNK9IOSurface25getCompressionTypeOfPlaneEj')
SURFACE_ID = '__ZNK9IOSurface12getSurfaceIDEv'
CACHE_MODE = '__ZNK9IOSurface12getCacheModeEv'
BASE_VA = 0xffffffe001004000

# What a script may run for real, what is recorded, what is broken on purpose (BREAK: a word of the command).
PYTHON = '''#!/bin/bash
echo "python3 $*" >> "$CALLS"
for a in "$@"; do case $a in -I|-B|-u) ;; *) script=$a; break ;; esac; done
case " $* " in *"${BREAK:-<none>}"*) echo "broken on purpose" >&2; exit 1 ;; esac
case $script in
  */build-native-kext.py)
    for a in "$@"; do [ "$last" != "$script" ] || name=$a; last=$a; done
    o=$FIXTURE/out/native-kexts/$name; mkdir -p "$o"; echo '[]' > "$o/objects.json"
    for s in PianoDwc3 PianoUsbNet UsbIdentity; do echo object > "$o/$s.o"; done ;;
  -|-c|*/probe-symbols.py|*/plugin-name.py|*/still-wallpaper.py|*/k27_tree.py) exec "$REAL_PYTHON" "$@" ;;
  */build-kernel.py) echo "$TREE_DIGEST" ;;
esac
'''
COMPILER = '''#!/bin/sh
prev=
for a in "$@"; do [ "$prev" != -o ] || { printf '#!/bin/sh\\nexit 0\\n' > "$a"; chmod +x "$a"; }; prev=$a; done
'''
NM = '''#!/bin/sh
[ -z "$NM_STATUS" ] || { echo "nm: broken on purpose" >&2; exit "$NM_STATUS"; }
case "$*" in
  *UsbIdentity.o) echo "0000 T __ZN8pianousb19unitIdentityMutableEv" ;;
  *PianoUsbNet.o) echo "     U __ZN8pianousb19unitIdentityMutableEv" ;;
  *) echo "     U _other" ;;
esac
'''


def macho(names, base=0, filetype=2):
    strings, table = b'\0', b''
    for name in names:
        table += struct.pack('<IBBHQ', len(strings), 0x0f, 1, 0, BASE_VA)
        strings += name.encode() + b'\0'
    header = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 2, filetype, 1, 24, 0, 0)
    at = base + 32 + 24
    return header + struct.pack('<6I', 2, 24, at, len(names), at + len(table), len(strings)) + table + strings


def collection(names, bundle=b'com.apple.iokit.IOSurface'):
    """A synthetic arm64 fileset with one bundle that defines these symbols."""
    entry = struct.pack('<IIQQII', 0x80000035, 72, BASE_VA, 0x1000, 32, 0) + bundle.ljust(40, b'\0')
    text = struct.pack('<II16s4Q4I', 0x19, 72, b'__TEXT', BASE_VA, 0x4000, 0, 0x4000, 1, 1, 0, 0)
    head = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 2, 12, 2, len(text + entry), 0, 0) + text + entry
    return head.ljust(0x1000, b'\0') + macho(names, 0x1000, 11)


def executable(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    path.chmod(0o755)


class Fixture:
    """A scratch repository: REPO's files as links, OWN (repository paths) as real files the test may write."""

    def __init__(self, base, own=()):
        self.root, self.tools = Path(base, 'repo'), Path(base, 'bin')
        self.calls = Path(base, 'calls')
        self.root.mkdir()
        self.link(REPO, self.root, [Path(path) for path in own] + [Path('tooling/k27/k27-sdk-env.sh')])
        executable(self.tools / 'python3', PYTHON)
        executable(self.tools / 'nm', NM)
        for name in ('cc', 'c++', 'xcrun'):
            executable(self.tools / name, COMPILER)
        for header in ('inc-hid/IOKit/hid/IOHIDDevice.h', 'inc-net-piano/IOKit/network/IOEthernetController.h'):
            path = self.root / 'headers' / header
            path.parent.mkdir(parents=True)
            path.touch()
        self.write('tooling/k27/k27-sdk-env.sh', 'KERNEL=${K27_KERNEL:-}\nK27_BASE=${K27_KC:-}\nK27_HEADER_ROOT=$D/headers\n'
                                                 'K27_PRIVATE_HEADERS=\n')
        dropped = ('PIANO_', 'K27_', 'K273_', 'KC_', 'DESK_', 'GFX_', 'TURNIP_', 'ADRENO830_')
        self.env = {key: value for key, value in os.environ.items() if not key.startswith(dropped)}
        # /opt/homebrew/bin is left out: a test that needs dtc or llvm brings its own.
        self.env.update(PATH=f'{self.tools}:/usr/bin:/bin:/usr/sbin:/sbin', CALLS=str(self.calls), FIXTURE=str(self.root),
                        HOME=str(base), REAL_PYTHON=sys.executable, PYTHONDONTWRITEBYTECODE='1', PIANO_STOP_AFTER='kexts')

    def link(self, source, target, own):
        for path in source.iterdir():
            below = [p.relative_to(path.name) for p in own if p.parts and p.parts[0] == path.name]
            if path.name in ('out', '.git', 'private') or Path() in below:
                continue
            if below:
                (target / path.name).mkdir()
                self.link(path, target / path.name, below)
            else:
                (target / path.name).symlink_to(path)

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data if isinstance(data, bytes) else data.encode())
        return str(path)

    def run(self, script, *args, **env):
        self.calls.write_text('')
        result = subprocess.run(['/bin/bash', str(self.root / script), *map(str, args)], cwd=self.root, env=self.env | env,
                                stdin=subprocess.DEVNULL, capture_output=True, text=True, errors='replace', timeout=100)
        self.called = self.calls.read_text()
        return result.returncode, result.stdout + result.stderr


spec = importlib.util.spec_from_file_location('imports', REPO / 'tooling/k27/check-kext-imports.py')
imports = importlib.util.module_from_spec(spec)
spec.loader.exec_module(imports)


class Case(unittest.TestCase):
    def fixture(self, *own):
        directory = tempfile.TemporaryDirectory(prefix='build-probes-')
        self.addCleanup(directory.cleanup)
        return Fixture(directory.name, own)

    def stopped(self, result, product, words=UNDECIDED):
        code, text = result
        self.assertNotEqual(code, 0, 'the build went on:\n' + text[-1500:])
        self.assertIn(words, text)
        self.assertFalse(product, 'a product after a probe that could not decide')

    def passed(self, result):
        self.assertEqual(result[0], 0, result[1][-1500:])
        self.assertNotIn(UNDECIDED, result[1])

    def kext(self, name, builder):
        """A builder without its shell host suites; returns run(env) -> (result, the recorded build-native-kext.py command)."""
        script = f'tooling/k27/build-native-{builder}.sh'
        fixture = self.fixture(script)
        executable(fixture.root / script, imports.object_step_script((REPO / script).read_text(), REPO, None))
        fixture.kernel = fixture.write('inputs/kernel', macho([HOLD, *USB_LOG]))
        fixture.kc = fixture.write('inputs/kc', collection([*LAYOUT, SURFACE_ID, CACHE_MODE]))
        fixture.env.update(K27_KERNEL=fixture.kernel, KC_BASE=fixture.kc, PIANO_TOUCH_NO_FIRMWARE='1', PIANO_TOUCH_CALIBRATION='',
                           LLVM_BIN=str(fixture.tools), LLVM_NM='/usr/bin/false')

        def run(**env):
            shutil.rmtree(fixture.root / f'out/native-kexts/{name}', ignore_errors=True)
            result = fixture.run(script, **env)
            return result, '\n'.join(line for line in fixture.called.splitlines() if 'build-native-kext.py' in line)
        fixture.build = run
        return fixture

    def symbol_probe(self, name, builder, variable, present, absent, defined, prepare=lambda fixture, path: None):
        """One symbol probe of one kext: PRESENT / ABSENT are the words of the object step's command."""
        fixture = self.kext(name, builder)
        make = macho if variable == 'K27_KERNEL' else collection
        healthy = fixture.kernel if variable == 'K27_KERNEL' else fixture.kc
        without = fixture.write('inputs/without', make(['_unrelated']))
        broken = {'truncated input': fixture.write('inputs/truncated', make(defined)[:40]),
                  'empty input': fixture.write('inputs/empty', b''),
                  'no symbol table entries': fixture.write('inputs/stripped', make([])),
                  'no such file': str(fixture.root / 'inputs/missing')}
        for path in (healthy, without, *broken.values()):
            prepare(fixture, Path(path))
        result, command = fixture.build()
        self.passed(result)
        for word in present:
            self.assertIn(word, command)
        result, command = fixture.build(**{variable: without})
        self.passed(result)
        for word in absent:
            self.assertIn(word, command)
        for what, path in broken.items():
            with self.subTest(broken=what):
                self.stopped(*fixture.build(**{variable: path}), words='' if what == 'no such file' else UNDECIDED)
        with self.subTest(broken='python3 fails'):
            self.stopped(*fixture.build(BREAK='probe-symbols.py'))
        return fixture

    # F1
    def test_touch_latency_hold(self):
        self.symbol_probe('PianoTouch', 'piano-touch', 'K27_KERNEL', ['PIANO_TOUCH_LATENCY_HOLD=1'],
                          ['PIANO_TOUCH_LATENCY_HOLD=0'], [HOLD])

    def test_ufs_latency_hold(self):
        fixture = self.symbol_probe('NativeUfs', 'ufs', 'K27_KERNEL', ['NATIVE_UFS_CPU_QOS=1'], ['NATIVE_UFS_CPU_QOS=0'], [HOLD])
        # A caller that links nothing says so (check-kext-imports.py): no kernel is then an answer, in as many words.
        result, command = fixture.build(K27_KERNEL='', PIANO_PROBE_INPUTS='none')
        self.passed(result)
        self.assertIn('skipped: no input (PIANO_PROBE_INPUTS=none', result[1])
        self.assertIn('NATIVE_UFS_CPU_QOS=0', command)
        # The statement excuses a missing input, not a broken one.
        self.stopped(*fixture.build(K27_KERNEL=str(fixture.root / 'inputs/empty'), PIANO_PROBE_INPUTS='none'))

    # F4
    def test_gop_surface_accessors(self):
        def cache(fixture, path):
            if path.is_file():
                key = hashlib.sha256(path.read_bytes()).hexdigest()[:16]
                fixture.write(f'out/k27/iomfb-abi/{key}/IOMobileFramebufferABI.h', '')
                fixture.write(f'out/k27/iomfb-abi/{key}/abi', '2')
        fixture = self.symbol_probe('NativeGopDisplay', 'gop-display', 'KC_BASE',
                                    ['PIANO_GOP_IOSURFACE_LAYOUT=1', 'PIANO_GOP_IOSURFACE_ID=1'],
                                    ['PIANO_GOP_IOSURFACE_LAYOUT=0', 'PIANO_GOP_IOSURFACE_ID=0'], [*LAYOUT, SURFACE_ID], cache)
        other = Path(fixture.write('inputs/other', collection([*LAYOUT, SURFACE_ID], b'com.apple.other')))
        cache(fixture, other)
        self.stopped(*fixture.build(KC_BASE=str(other)))
        self.stopped(*fixture.build(BREAK=SURFACE_ID))   # the second probe alone

    def test_dpu_cache_mode(self):
        self.symbol_probe('PianoDpu', 'piano-dpu', 'KC_BASE', ['PIANO_DPU_IOSURFACE_CACHE_MODE=1'],
                          ['PIANO_DPU_IOSURFACE_CACHE_MODE=0'], [CACHE_MODE])

    # W-206's own probe, and F10
    def test_dwc3_log_wake_and_identity(self):
        fixture = self.symbol_probe('PianoDwc3', 'piano-dwc3', 'K27_KERNEL', ['UsbIdentity.cpp'], ['LogWakeFallback.cpp'],
                                    [*USB_LOG])
        _, command = fixture.build()
        self.assertNotIn('LogWakeFallback.cpp', command)
        code, text = fixture.build(NM_STATUS='1')[0]
        self.assertNotEqual(code, 0)
        self.assertIn('build probe "unit identity storage" could not decide', text)
        self.assertIn('nm: broken on purpose', text)

    # F8
    def test_thermal_tables(self):
        fixture = self.kext('PianoThermal', 'piano-thermal')
        dtb = fixture.write('inputs/dtb', b'dt')
        checks = ('check-thermal-map.py', 'check-adc-map.py', 'check-tsens-irq.py')
        self.stopped(*fixture.build(PIANO_DTB=dtb))                                       # no dtc in PATH
        executable(fixture.tools / 'dtc', '#!/bin/sh\n')
        self.stopped(*fixture.build(PIANO_DTB=str(fixture.root / 'inputs/missing')))      # no DT
        self.passed(fixture.build(PIANO_DTB=dtb)[0])
        for check in checks:
            self.assertIn(f'{check} {dtb}', fixture.called)
        result, command = fixture.build(PIANO_DTB=dtb, BREAK='check-adc-map.py')
        self.assertNotEqual(result[0], 0)
        self.assertFalse(command)
        self.passed(fixture.build(PIANO_DTB=str(fixture.root / 'inputs/missing'), PIANO_PROBE_INPUTS='none')[0])
        self.assertNotIn(checks[0], fixture.called)

    def test_source_lints(self):
        """A grep that fails is not "no store in the headers"; the audio family check does not vanish with its collection."""
        def lint(row):
            name, builder = row
            fixture = self.kext(name, builder)
            healthy = fixture.build()
            executable(fixture.tools / 'grep', '#!/bin/sh\necho "grep: broken on purpose" >&2\nexit 2\n')
            return name, healthy, fixture.build()
        kexts = (('PianoBluetooth', 'piano-bluetooth'), ('PianoCamera', 'piano-camera'), ('PianoDp', 'piano-dp'),
                 ('PianoIR', 'piano-ir'), ('PianoTorch', 'piano-torch'), ('PianoUsbHost', 'piano-usbhost'))
        with concurrent.futures.ThreadPoolExecutor(3) as pool:
            for name, (healthy, command), broken in pool.map(lint, kexts):
                with self.subTest(kext=name):
                    self.assertIn(f'build-native-kext.py {name} ', command, healthy[1][-1500:])
                    self.assertNotIn(UNDECIDED, healthy[1])
                    self.stopped(*broken)

    def test_audio_family_check(self):
        fixture = self.kext('PianoAudio', 'piano-audio')
        fixture.build()
        self.assertIn('check-audio2-family.py', fixture.called)
        code, text = fixture.build(KC_BASE=str(fixture.root / 'inputs/missing'))[0]
        self.assertNotEqual(code, 0)
        self.assertIn(UNDECIDED, text)

    # F2
    def test_image_kext_list(self):
        script = 'tooling/k27/build-native-image.sh'
        kexts = {'PianoTouch': 'piano-touch', 'PianoPower': 'piano-power', 'PianoXhciHost': 'piano-xhcihost'}
        builders = [f'tooling/k27/build-native-{name}.sh' for name in kexts.values()]
        fixture = self.fixture(*builders)
        for name, path in zip(kexts, builders):
            executable(fixture.root / path, f'#!/bin/bash\ntouch "$FIXTURE/built-{name}"\n')
        knows = fixture.write('builders/knows.py', '# KC_NATIVE_PLACEMENT\n')
        older = fixture.write('builders/older.py', '# first fit\n')
        tree = fixture.root / 'legacy'
        fixture.write('legacy/scripts/kc-build.py', '# KC_NATIVE_PLACEMENT\n')
        env = dict(PIANO_KEXT_LIST=fixture.write('list', 'PianoPower\nPianoTouch\n'), KC_LINE='k27')

        def build(**extra):
            for path in fixture.root.glob('built-*'):
                path.unlink()
            return fixture.run(script, **env, **extra), {path.name[6:] for path in fixture.root.glob('built-*')}
        everything = {'PianoPower', 'PianoTouch', 'PianoXhciHost'}
        for extra, expected in (({}, everything), ({'KC_BUILDER': knows}, everything),
                                ({'KC_BUILDER': older}, everything - {'PianoTouch'}),
                                ({'KC_BUILDER': older, 'PIANO_K27_TREE': str(tree)}, everything),
                                ({'KC_BUILDER': knows, 'KC_NATIVE_PLACEMENT': 'first-fit'}, everything - {'PianoTouch'}),
                                ({'KC_BUILDER': 'gone', 'PIANO_USBHOST_STACK_DROP': ''}, everything)):
            with self.subTest(**extra):
                result, built = build(**extra)
                self.passed(result)
                self.assertEqual(built, expected)
        for extra in ({'KC_BUILDER': str(fixture.root / 'gone.py')},
                      {'KC_BUILDER': knows, 'PIANO_K27_TREE': str(fixture.root / 'no-tree')}):
            with self.subTest(**extra):
                self.stopped(*build(**extra))

    # F3
    def test_still_wallpaper(self):
        scripts = {'tooling/k27/build-desktop-images.sh': ('desk', dict(
            DESK_KC='in/kc', DESK_ADT='in/adt', DESK_FD='in/fd', DESK_SEED='in/seed', DESK_TRUST='in/trust')),
            'tooling/k27/build-gfx-test-images.sh': ('fix', dict(
                GFX_KC='in/kc', GFX_ADT='in/adt', GFX_FD='in/fd', GFX_INPUT_SEED='in/seed', GFX_INPUT_TRUST='in/trust',
                GFX_BUNDLE='in/bundle'))}
        for script, (image, env) in scripts.items():
            with self.subTest(script=script):
                fixture = self.fixture()
                (fixture.root / 'out/turnip-a830').mkdir(parents=True)
                executable(fixture.tools / 'grep', '#!/bin/sh\nexit 0\n')   # the collection and seed have everything
                for name in ('kc', 'adt', 'fd', 'seed', 'trust', 'bundle/Contents/MacOS/libvulkan_freedreno.dylib'):
                    fixture.write(f'in/{name}', b'')
                picture = '--file out/wallpaper/still.png:'
                # The last lines hash the images, which the stand-in does not write: only the staging is judged here.
                _, text = fixture.run(script, image, **env)
                self.assertIn(picture, fixture.called, text[-1500:])
                self.assertIn('build-ram-images.py', fixture.called)
                self.assertNotIn(UNDECIDED, text)
                result = fixture.run(script, image, BREAK='still-wallpaper.py', **env)
                self.stopped(result, 'build-ram-images.py' in fixture.called)
                self.assertIn('broken on purpose', result[1])

    # F5
    def test_turnip_abi_version(self):
        header = 'package/PianoA830/adreno830/NativeAdrenoABI.h'
        script = 'tooling/metal/build-turnip-a830.sh'
        fixture = self.fixture(header)
        real = (REPO / header).read_bytes()
        env = {'TREE_DIGEST': 'tree', 'TURNIP_MESA_DIR_SHA256': 'tree', 'TURNIP_FRONTEND_DIR_SHA256': 'tree'}
        for name, path in (('TURNIP_MESA_DIR', 'mesa/meson.build'), ('PIANO_METAL_BRIDGE', 'bridge.a'),
                           ('TURNIP_FRONTEND_DIR', 'frontend/NativeBridgeMetalFrontend.mm'), ('TURNIP_BIND_HELPER', 'bind.py')):
            path = Path(fixture.write(f'inputs/{path}', name))
            env[name] = str(path.parent if name.endswith('_DIR') else path)
            env.setdefault(f'{name}_SHA256', hashlib.sha256(name.encode()).hexdigest())
        override = dict(PIANO_A830_ABI=fixture.write('override.h', real), PIANO_A830_ABI_SHA256=hashlib.sha256(real).hexdigest())
        fixture.write(header, real)
        for extra in ({}, override):
            self.passed(fixture.run(script, '--check-inputs', **env, **extra))
        fixture.write(header, 'enum {};\n')          # the lookup fails: the override must not be compared with itself
        for extra in ({}, override):
            with self.subTest(override=bool(extra)):
                result = fixture.run(script, '--check-inputs', **env, **extra)
                self.stopped(result, 'Metal inputs verified' in result[1])
        (fixture.root / header).unlink()             # no checkout header at all: the override is the one version there is
        self.passed(fixture.run(script, '--check-inputs', **env, **override))

    # F6
    def test_installer_boot_image(self):
        fixture = self.fixture()
        fixture.write('bin-fake/piano-fake-shims', '')
        executable(fixture.root / 'bin-fake/fastboot', '#!/bin/sh\necho "slot-successful:a: yes"\n')
        out = fixture.root / 'install'
        for name in ('gpt.json', 'esp-pad2.json', 'store-header.bin'):
            fixture.write(f'install/{name}', '{}')
        fixture.write('backup/unit/backup-1/manifest.json', '{}')
        env = dict(PIANO_PERSIST_OUT=str(out), PIANO_INSTALL_ASSUME_YES='1', PIANO_TEST_NO_REAL_DEVICE='1',
                   PIANO_BACKUP_DIR=str(fixture.root / 'backup'), PIANO_INSTALL_FASTBOOT=str(fixture.root / 'bin-fake/fastboot'))

        def stage(name, boot, **extra):
            if boot is None:
                (out / 'boot.json').unlink(missing_ok=True)
            else:
                (out / 'boot.json').write_text(boot)
            result = fixture.run('tooling/persist/install-pad2.sh', '-s', 'unit', name, **env, **extra)
            return result, [line for line in fixture.called.splitlines() if 'maint-session.py' in line]
        result, sessions = stage('system', '{"signed": {"boot-new-signed.img": {}}}')
        self.passed(result)
        self.assertIn('--boot-image boot-new-signed.img', sessions[0])
        self.assertIn(' boot-a esp ', sessions[0])
        for boot in (None, '', '{"signed": ', '{}', '{"signed": {}}'):
            with self.subTest(boot=boot):
                self.stopped(*stage('system', boot))
        result, sessions = stage('system', None, PIANO_INSTALL_BOOT='named.img')
        self.passed(result)
        self.assertIn('--boot-image named.img', sessions[0])
        # A stage that neither plans nor writes boot_a needs no boot image, and names none.
        result, sessions = stage('gpt', None)
        self.passed(result)
        self.assertNotIn('--boot-image', sessions[0])

    # F7
    def test_relink_release_marker(self):
        fixture = self.fixture()
        header = 'package/PianoA830/adreno830/NativeAdrenoABI.h'
        fixture.write(f'prepared/work/piano/{header}', (REPO / header).read_bytes())
        fixture.write('prepared/work/frontend/source.mm', '')
        script = 'tooling/metal/c179/relink-plugin.sh'
        pins = [line.split('=')[1].strip() for line in (REPO / script).read_text().splitlines() if 'FRONTEND_PIN=' in line]
        bridge_pin, installed_pin = pins

        def relink(marker, digest):
            path = fixture.root / 'prepared/release'
            path.unlink(missing_ok=True)
            if marker is not None:
                path.write_text(marker)
            return fixture.run(script, fixture.root / 'prepared', fixture.root / 'bridge.a', TREE_DIGEST=digest)
        mismatch = 'FRONTEND_DIR digest mismatch'
        for marker, pin, other in (('c178\n', bridge_pin, installed_pin), ('c179\n', bridge_pin, installed_pin),
                                   ('installed-direct\n', installed_pin, bridge_pin)):
            with self.subTest(marker=marker):   # the marker picks the pin, as before
                self.assertNotIn(mismatch, relink(marker, pin)[1])
                self.assertIn(mismatch, relink(marker, other)[1])
        for marker in (None, '', 'installed-dir'):
            with self.subTest(marker=marker):
                self.stopped(relink(marker, bridge_pin), (fixture.root / 'prepared/NativeAdrenoMetal').exists())

    def test_platform_options_patch(self):
        """prepare-k27-tree.sh: a patch file git cannot read is not "the patch is not in the tree"."""
        patch = 'patches/armdtplatform/0001-exclude-options-from-createNubs.patch'
        fixture = self.fixture(patch, 'tooling/k27/k27-tree.sh')
        fixture.write('tooling/k27/k27-tree.sh', 'PIANO_K27_TREE=$FIXTURE/tree\n')
        fixture.write('tree/out/k27/src/platform/ArmDTPlatform/ArmDTPlatform.cpp', 'int x;\n')
        fixture.write('kc', b'kc')
        env = dict(PIANO_K27_TREE=str(fixture.root / 'tree'), K273_KC=str(fixture.root / 'kc'), K273_TREE=str(fixture.root / 'tree'))
        change = '--- a/ArmDTPlatform.cpp\n+++ b/ArmDTPlatform.cpp\n@@ -1 +1 @@\n-int {};\n+int {};\n'
        for text, words, there in ((change.format('y', 'x'), 'already present in the selected tree', True),
                                   (change.format('x', 'y'), 'already present in the selected tree', False),
                                   ('not a patch\n', UNDECIDED, True)):
            with self.subTest(patch=text):
                fixture.write(patch, text)
                code, output = fixture.run('tooling/k273/prepare-k27-tree.sh', **env)
                (self.assertIn if there else self.assertNotIn)(words, output)
                if there:
                    self.assertNotEqual(code, 0)

    def test_helper(self):
        def shell(body):
            result = subprocess.run(['/bin/bash', '-c', f'set -euo pipefail\n. "$1"\n{body}\necho "went on"', 'probe',
                                     str(REPO / 'tooling/k27/probe.sh')], capture_output=True, text=True, timeout=20)
            return result.returncode, result.stdout, result.stderr
        for body, out in (("probe_output v name printf 'a b\\nc'; echo \"$v\"", 'a b\nc\nwent on\n'),
                          ("probe_answer v name 'yes|no' echo no; echo \"$v\"", 'no\nwent on\n'),
                          ('if probe_match name grep -c b <<< b; then echo yes; fi', '1\nyes\nwent on\n'),
                          ('probe_match name grep -q a <<< b || echo no', 'no\nwent on\n'),
                          ('probe_input name /dev/null || true', None)):
            with self.subTest(body=body):
                code, stdout, stderr = shell(body)
                if out is None:   # a device is not an input file
                    self.assertEqual((code, stdout), (1, ''))
                else:
                    self.assertEqual((code, stdout, stderr), (0, out, ''))
        for body, words in (("probe_output v name sh -c 'echo partial; echo why >&2; exit 3'", ('why', 'exit status 3', 'sh -c')),
                            ('probe_output v name true', ('no output from: true',)),
                            ('probe_output v name /no/such/tool', ('exit status 127', '/no/such/tool')),
                            ("probe_answer v name 'yes|no' echo maybe", ('"maybe" is none of yes|no',)),
                            ("probe_answer v name 'yes|no' echo 'yes|no'", ('is none of',)),
                            ('if probe_match name grep -q a /no/such/file; then :; fi', ('/no/such/file', 'exit status 2')),
                            ('probe_input name ""', ('no file is named',))):
            with self.subTest(body=body):
                code, stdout, stderr = shell(body)
                self.assertEqual((code, stdout), (1, ''))
                for word in (f'build probe "name" {UNDECIDED}', *words):
                    self.assertIn(word, stderr)

    def test_real_inputs(self):
        """The probe on the linked kernel and Apple collection, when this machine names them."""
        kernel, kc = (Path(os.environ.get(name) or '/nonexistent') for name in ('K27_KERNEL', 'KC_BASE'))
        rows = [([kernel, '_panic'], [kernel, '_no_such_symbol'])] if kernel.is_file() else []
        bundle = ['--bundle', 'com.apple.iokit.IOSurface', kc]
        rows += [([*bundle, *LAYOUT], [*bundle, '_no_such_symbol'])] if kc.is_file() else []
        if not rows:
            self.skipTest('neither K27_KERNEL nor KC_BASE names a file')
        for present, absent in rows:
            for args, answer in ((present, 'present'), (absent, 'absent')):
                got = subprocess.run([sys.executable, '-B', REPO / 'tooling/k27/probe-symbols.py', *args], capture_output=True, text=True)
                self.assertEqual((got.returncode, got.stdout), (0, answer + '\n'), got.stderr)


def run_one(test):
    output = io.StringIO()
    return unittest.TextTestRunner(output, verbosity=2).run(test).wasSuccessful(), output.getvalue()


if __name__ == '__main__':
    # Independent scratch repositories, mostly waiting for subprocesses: four at a time (or the names given, as unittest takes them).
    loader = unittest.defaultTestLoader
    names = sys.argv[1:] or [f'Case.{name}' for name in loader.getTestCaseNames(Case)]
    with concurrent.futures.ThreadPoolExecutor(4) as jobs:
        results = list(jobs.map(run_one, [loader.loadTestsFromName(name, sys.modules[__name__]) for name in names]))
    for _, text in results:
        print(text, end='')
    print(f'test-build-probes: {sum(ok for ok, _ in results)} of {len(results)} passed')
    sys.exit(not all(ok for ok, _ in results))
