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
import shlex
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
  *PianoWifiEthernet.o)
    echo "                 (undefined) external _other"
    for n in $NM_SLOTS; do echo "                 (undefined) external __ZN18IONetworkInterface31_RESERVEDIONetworkInterface${n}Ev"; done ;;
  *) echo "     U _other" ;;
esac
'''


# The system's tool, but for the one command line that holds the chosen word: the probe under test fails, its neighbours do not.
SELECTIVE = '''#!/bin/sh
case "$*" in *{word}*) echo "{name}: broken on purpose" >&2; exit 2 ;; esac
exec "{real}" "$@"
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

    def break_tool(self, name, word=''):
        """NAME fails when its arguments hold WORD (always, without one) and is the real tool otherwise; returns the undo."""
        path = self.tools / name
        executable(path, SELECTIVE.format(name=name, word=shlex.quote(word) if word else '',
                                          real=shutil.which(name, path='/usr/bin:/bin:/usr/sbin:/sbin') or '/usr/bin/false'))
        return path.unlink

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

    def broken_tool(self, fixture, tool, word, run, words=UNDECIDED):
        """RUN with TOOL failing on the one command that holds WORD: it stops, naming the probe; RUN is healthy again afterwards."""
        with self.subTest(tool=tool, word=word):
            undo = fixture.break_tool(tool, word)
            code, text = run()
            undo()
            self.assertNotEqual(code, 0, 'it went on:\n' + text[-1500:])
            self.assertIn(words, text)
            self.assertIn(f'{tool}: broken on purpose', text)

    def lines(self, script, first, end):
        """SCRIPT's own lines from the one that holds FIRST up to (not with) the next that holds END, for a script no host test runs whole."""
        rows = (REPO / script).read_text().splitlines(True)
        start = next(n for n, row in enumerate(rows) if first in row)
        return ''.join(rows[start:next(n for n in range(start + 1, len(rows)) if end in rows[n])])

    def shell(self, fixture, *text, **env):
        """The lines under the builders' shell options, in the scratch repository; 'went on' in the output when they were passed."""
        fixture.write('lines.sh', '\n'.join(('set -euo pipefail', f'. {shlex.quote(str(REPO / "tooling/k27/probe.sh"))}',
                                             'fail() { echo "FAIL: $*"; exit 1; }', *text, 'echo went on')))
        return fixture.run('lines.sh', **env)

    def kext(self, name, builder, *own):
        """A builder without its shell host suites; returns run(env) -> (result, the recorded build-native-kext.py command)."""
        script = f'tooling/k27/build-native-{builder}.sh'
        fixture = self.fixture(script, *own)
        for path in own:
            fixture.write(path, (REPO / path).read_bytes())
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

    # The review of 12-25: each command of a chain by itself, not its neighbours.
    def test_camera_store_allowlist(self):
        header = 'package/PianoCamera/CameraStream.h'
        fixture = self.kext('PianoCamera', 'piano-camera', header)
        run = lambda: fixture.build()[0]
        self.passed(run())
        self.broken_tool(fixture, 'grep', 'ops\\.wr(Quiet)?\\(', run)               # both greps of the pair
        self.broken_tool(fixture, 'grep', 'pa, v(alue)?', run)                      # the second, which reads the first's lines
        self.passed(run())
        with (fixture.root / header).open('a') as stream:
            stream.write('    ops.wr(pa, 5);\n')
        code, text = run()
        self.assertNotEqual(code, 0)
        self.assertIn('Error: CameraStream.h stores outside put()/putQuiet()', text)

    def test_wifi_reserved_slots(self):
        fixture = self.kext('PianoWifiEthernet', 'piano-wifi-ethernet')
        run = lambda slots='11 15': fixture.build(NM_SLOTS=slots)[0]
        self.passed(run())
        self.passed(run(''))
        for slots in ('7', '11 7 15', '16'):
            with self.subTest(slots=slots):
                code, text = run(slots)
                self.assertNotEqual(code, 0)
                self.assertIn('names a reserved IONetworkInterface slot', text)

    def test_wifi_reserved_slot_probe(self):
        fixture = self.kext('PianoWifiEthernet', 'piano-wifi-ethernet')
        run = lambda: fixture.build(NM_SLOTS='7')[0]                                # a slot the healthy check refuses
        self.broken_tool(fixture, 'grep', '(undefined)', run)
        self.broken_tool(fixture, 'grep', '1[1-5]Ev', run)
        self.stopped(fixture.build(NM_STATUS='1')[0], False)

    def test_copies_have_not_drifted(self):
        """Two readers that both fail are not two equal files."""
        def check(row):
            name, builder, files = row
            own = [f'package/{name}/{file}' for file in files]
            fixture = self.kext(name, builder, *own)
            run = lambda: fixture.build()[0]
            healthy, results = run(), []
            for file, path in zip(files, own):
                undo = fixture.break_tool('tail', '/' + file)
                results.append((file, 'tail', run()))
                undo()
                text = (fixture.root / path).read_text()
                fixture.write(path, text + 'int drifted;\n')
                results.append((file, 'drift', run()))
                fixture.write(path, text)
            undo = fixture.break_tool('sed', 'namespace piano')
            results.append(('SmmuStream.h', 'sed', run()) if 'SmmuStream.h' in files else ('', '', None))
            undo()
            return name, healthy, results
        volume = ('FatVolume.c', 'FatVolume.h')
        kexts = (('PianoAudio', 'piano-audio', (*volume, 'SmmuStream.h', 'BitI2c.h')),
                 ('PianoSensors', 'piano-sensors', (*volume, 'SmmuStream.h')),
                 ('PianoVideo', 'piano-video', (*volume, 'QcomMdt.c', 'QcomMdt.h')), ('PianoWifi', 'piano-wifi', volume))
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            for name, healthy, results in pool.map(check, kexts):
                self.assertNotIn('has drifted', healthy[1])
                self.assertNotIn(UNDECIDED, healthy[1])
                for file, what, result in results:
                    if result is None:
                        continue
                    with self.subTest(kext=name, file=file, what=what):
                        self.assertNotEqual(result[0], 0, result[1][-1500:])
                        self.assertIn(f'{name}/{file} has drifted' if what == 'drift' else UNDECIDED, result[1])

    def test_mac_tools_are_built(self):
        """The user-space tool's build check needs no uname: a failed one skipped it."""
        for name, builder, tool in (('PianoIR', 'piano-ir', 'piano-ir'), ('PianoTorch', 'piano-torch', 'piano-torch')):
            fixture = self.kext(name, builder)
            product = fixture.root / f'out/native-kexts/{name}/host-tests/{tool}'
            executable(fixture.tools / 'uname', '#!/bin/sh\nexit 1\n')
            for system, there in (('darwin27', True), ('linux-gnu', False)):
                with self.subTest(kext=name, system=system):
                    fixture.build(OSTYPE=system)
                    self.assertEqual(product.exists(), there)

    def test_mipps_packaging(self):
        fixture = self.fixture()
        script = 'tooling/k27/check-mipps-packaging.sh'
        executable(fixture.tools / 'mdir', '#!/bin/sh\nexit ${MDIR_STATUS:-0}\n')
        without = f'built without a key file ({"priv" + "ate"}/charging/mipps-keys.bin)'
        pinned = '(private pin matched): MiPPS ready'
        run = lambda *text, args='piano-power-mipps=1', **env: fixture.run(
            script, fixture.write('in/kc', '\0'.join(('kc', *text))), 'esp', args, **env)
        self.passed(run(pinned))
        self.passed(run(without, args=''))
        for result in (run(), run(without), run(pinned, without), run(pinned, MDIR_STATUS='1')):
            self.assertEqual(result[0], 1)
            self.assertIn('MiPPS is not packaged', result[1])
        self.broken_tool(fixture, 'grep', 'built without', lambda: run(pinned, without))
        self.broken_tool(fixture, 'grep', 'pin matched', lambda: run(pinned))

    def test_pm_image_kernel_support(self):
        fixture = self.fixture()
        symbols = 'piano_cpuidle_enter piano_s2idle_enter '
        env = {name: fixture.write(f'in/{name}', symbols) for name in ('PM_KC', 'PM_ADT', 'PM_FD', 'PM_SEED', 'PM_TRUST')}
        def run():
            result = fixture.run('tooling/k27/build-pm-test-images.sh', 'cancel0', **env)
            return result[0], result[1] + fixture.called
        built = '--out out/ram-pm-cancel0'
        _, text = run()
        self.assertIn('skipped', text)
        self.assertNotIn(built, text)
        fixture.write('in/PM_KC', symbols + 'piano_s2idle_cancel_window')
        self.assertIn(built, run()[1])
        self.broken_tool(fixture, 'grep', 'piano_s2idle_cancel_window', run)

    def test_turnip_environment(self):
        """The driver's own variables never reach the build; no failed env or grep keeps them."""
        fixture = self.fixture()
        script = 'tooling/metal/build-turnip-a830.sh'
        body = self.lines(script, 'for v in $(', 'export PATH=')
        check = 'echo "left:${IR3_SHADER_DEBUG-}${TU_DEBUG-}${MESA_SHADER_CACHE_DIR-}${NIR_DEBUG-}${FD_MESA_DEBUG-}:${MESA_OTHER-}"'
        env = dict(IR3_SHADER_DEBUG='a', TU_DEBUG='b', MESA_SHADER_CACHE_DIR='c', NIR_DEBUG='d', FD_MESA_DEBUG='two words', MESA_OTHER='kept')
        for tool in (None, 'grep', 'env'):
            with self.subTest(broken=tool):
                undo = fixture.break_tool(tool) if tool else lambda: None
                self.assertIn('left::kept\n', self.shell(fixture, body, check, **env)[1])
                undo()

    def test_stamps(self):
        """The input lists that decide "nothing changed": a list that could not be made is no stamp."""
        fixture = self.fixture()
        for name in ('src/a/x', 'src/k/x', 'src/tests/x', 'src/piano-gpu-firmware.json', 'seed', 'trust', 'out/turnip-a830/tu-debug-gfx-n',
                     'out/soft-metal/NativeSoftMetal.bundle/x', 'metal/bundle/x', 'out/wallpaper/x'):
            fixture.write(name, name)
        names = {'A': 'src/a', 'K': 'src/k', 'B': 'src', 'D': str(fixture.root), 'BASE_SEED': 'seed', 'BASE_TRUST': 'trust',
                 'METAL_OUT': 'metal', 'A830_BUNDLE': 'bundle', 'A830_TU_DEBUG': 'sysmem', 'INPUT_SEED': 'seed', 'INPUT_TRUST': 'trust',
                 'BUNDLE': 'metal/bundle', 'ILOG': '', 'WALL': 'still'}
        image, end = 'tooling/k27/build-native-image.sh', '  if [ "$(cat '
        for script, first, end, broken in (
                ('tooling/k27/build-native-piano-a830.sh', 'STAMP=$( {', 'if [ "$HT"', (('find', 'src/tests'), ('shasum', 'src/a/x'))),
                (image, 'STAMP=$( {', end, (('shasum', 'stage-soft-metal.py'), ('find', 'NativeSoftMetal'), ('shasum', 'bundle/x'))),
                (image, 'find "$METAL_OUT', end, (('shasum', 'stage-soft-metal.py'), ('find', 'metal/bundle'), ('shasum', 'bundle/x'))),
                ('tooling/k27/build-gfx-test-images.sh', 'stamp=$( {', end,
                 (('shasum', 'stage-soft-metal.py'), ('find', 'metal/bundle'), ('shasum', 'bundle/x'), ('shasum', 'still-wallpaper.sh')))):
            body = self.lines(script, first, end)
            if 'STAMP=$(' not in body and 'stamp=$(' not in body:      # found by its second line: take the first as well
                rows = (REPO / script).read_text().splitlines(True)
                body = rows[next(n for n, row in enumerate(rows) if first in row) - 1] + body
            run = lambda: self.shell(fixture, 'set -- n; FILES=()', body, 'echo "stamp:${STAMP:-${stamp:-}}"', **names)
            code, text = run()
            self.assertEqual(code, 0, text)
            self.assertRegex(text, r'stamp:[0-9a-f]{16}\n')
            for tool, word in broken:
                self.broken_tool(fixture, tool, word, run, words='')

    def test_native_host_lints(self):
        """The host tests of the tools under tooling/native: "the installed build carries no ..." with a grep that failed."""
        native = 'tooling/native/'
        settings = native + 'piano-power-settings/tests/run-power-settings-host.sh'
        pane = native + 'piano-power-settings/pane/tests/'
        # The words the installed build has to have, from the script's own list.
        wanted = shlex.split(self.lines(settings, 'for s in machdep.', '; do').replace('\\\n', ' ').replace('for s in', ''))
        wanted += ['machdep.piano_bootflag', 'piano-bootflag-write=1', 'bootflag-set',
                   'reserved for the Windows tile (once-/default-Windows), not offered yet']
        log = "eventMessage: mapped file is not"
        out = 'out=$PWD; mkdir -p b installed; '
        rows = (
            (native + 'piano-keepawake/tests/run-keepawake-host.sh', 'strings "$out/installed', "echo '  ok    warning-free", out, '',
             ['/private/var/piano/keepawake.force'], 'sim-power', ['PIANO_KEEPAWAKE_']),
            (pane + 'run-pane-host.sh', 'strings "$out/b/', "echo '  ok    pane and app", out, '', ['PianoTabletPane'], 'sysctlbyname',
             ['machdep']),
            (settings, 'strings "$out/piano-power-settings"', "echo '  ok    warning-free", out, '', wanted, 'askForPassword',
             ['PIANO_PS_', 'com.apple.screensaver', 'askForPassword']),
            (settings, "'waits for a login'", '[ "$(calls)"', 'LOG=text', '', ['applied'], 'screen lock', ['askForPassword']),
            (settings, "'^screen_lock'", "echo '  ok    --check:", 'out=$PWD; cp text check4', '', ['console_uid=501'], 'screen_lock 1',
             ['askForPassword']),
            (pane + 'run-pane-check-host.sh', """[[:space:]]' "$fx/s-fix\"""", 'verdict "$fx/s-fix"', 'fx=$PWD; cp text s-fix', '',
             ['Timestamp'], 'x log[1:a] y', ['log\\[']),
            (pane + 'run-pane-check-host.sh', 'verdict() {', 'old_verdict() {', 'fx=$PWD',
             'verdict text > got; [ "$(cat got)" = PASS ] || fail refused', ['Timestamp', f'x log[1:a] {log}'], f'x Finder[1:a] {log}',
             ['-v', 'mapped file is not']),
            (native + 'ram-m0/test-ram-m0.sh', "memory_pressure +-'", 'summary_rc=0',
             'T=$PWD; cp text ram-m0-tab.sh; ok() { "$2" || fail "$1"; }', '', ['memory_pressure'], 'memory_pressure -l warn',
             ['memory_pressure']))
        for script, first, end, before, after, clean, dirty, words in rows:
            fixture = self.fixture()
            executable(fixture.tools / 'strings', '#!/bin/sh\ncat text\n')
            body = self.lines(script, first, end)

            def run(extra=()):
                fixture.write('text', '\n'.join((*clean, *extra)) + '\n')
                return self.shell(fixture, before, body, after)
            with self.subTest(script=script, first=first):
                self.passed(run())
                code, text = run([dirty])
                self.assertNotEqual(code, 0)
                self.assertIn('FAIL: ', text)
                for word in words:
                    self.broken_tool(fixture, 'grep', word, lambda: run([dirty]))

    def test_checks_before_and(self):
        """"check && next" as a statement: errexit does not see the check fail."""
        native = 'tooling/native/'
        monitor = native + 'piano-monitor-app/tests/run-monitor-app-host.sh'
        remote = native + 'piano-remote/tests/run-engine-host.sh'
        for script, first, end, before, tool, word in (
                ('tooling/k27/build-piano-micns.sh', 'tests/tap_host.c', '\n', 'CC=cc A=a T=$PWD', 'cc', 'tap_host.c'),
                ('tooling/k27/build-native-gop-display.sh', 'gen-iomfb-abi.py" "$KC_BASE"', 'else', 'D=d KC_BASE=kc CACHE=$PWD; touch IOMobileFramebufferABI.h.tmp',
                 'python3', 'gen-iomfb-abi.py'),
                (native + 'piano-power-settings/pane/tests/run-pane-host.sh', 'pane_model_host.c', "echo '2. view'", 'out=$PWD flags=(-O1)',
                 'xcrun', 'pane_model_host.c'),
                (monitor, 'plutil -lint', '/usr/libexec', 'out=$PWD', 'plutil', '-lint'),
                (monitor, 'codesign --verify', 'codesign -dvvv', 'out=$PWD', 'codesign', '--verify'),
                (remote, '# --- mini irlib', 'if [ ! -f tooling/ir/build-irlib.py ]', 'mkdir -p out/ir; touch out/ir/irlib-mini.bin', 'find', '-newer')):
            with self.subTest(script=script, tool=tool):
                fixture = self.fixture()
                for name in ('plutil', 'codesign'):
                    executable(fixture.tools / name, '#!/bin/sh\n')
                body = self.lines(script, first, end)
                if script.endswith('micns.sh'):        # the compiler's line and the one that runs its product
                    rows = (REPO / script).read_text().splitlines(True)
                    at = next(n for n, row in enumerate(rows) if first in row)
                    body = ''.join(rows[at:at + 2])
                if script == remote:
                    body += ':; fi\n'
                run = lambda: self.shell(fixture, before, body)
                self.passed(run())
                self.broken_tool(fixture, tool, word, run, words='')
        # The bundle's key: the value is not "true".
        fixture = self.fixture()
        plist = fixture.write('PianoMonitor.app/Contents/Info.plist', '{ LSUIElement = false; }')
        body = self.lines(monitor, 'Print :LSUIElement', 'codesign --verify')
        self.assertNotEqual(self.shell(fixture, 'out=$PWD', body)[0], 0)
        Path(plist).write_text('{ LSUIElement = true; }')
        self.passed(self.shell(fixture, 'out=$PWD', body))

    def test_keepawake_assertions(self):
        """"No assertion is left" is an answer of pmset, not of a pmset that failed."""
        script = 'tooling/native/piano-keepawake/tests/run-keepawake-host.sh'
        fixture = self.fixture()
        executable(fixture.tools / 'sleep', '#!/bin/sh\n')
        body = self.lines(script, 'ours() {', 'sim power battery')
        run = lambda count='0': self.shell(fixture, 'pid=1 pmset_ok=1', body, f'wait_pmset {count}')
        executable(fixture.tools / 'pmset', '#!/bin/sh\necho "  pid 2(other): x"\n')
        self.passed(run())
        self.assertIn('0 assertion(s)', run()[1])
        self.assertNotEqual(run('1')[0], 0)
        self.broken_tool(fixture, 'grep', 'pid 1(piano-keepawake)', run, words='could not be read')
        executable(fixture.tools / 'pmset', '#!/bin/sh\necho "pmset: broken on purpose" >&2\nexit 1\n')
        code, text = run()
        self.assertNotEqual(code, 0, text)
        self.assertIn('could not be read', text)

    def test_usbc_arms(self):
        script = 'tooling/native/tests/test-piano-usbc.sh'
        fixture = self.fixture()
        run = lambda: fixture.run(script)
        self.passed(run())
        self.broken_tool(fixture, 'awk', '{print $1}', run, words='')
        self.broken_tool(fixture, 'sed', 'piano_usbc', run, words='')

    def test_python_lookups(self):
        """The same shape in the Python tools: git, lipo or an unreadable source is an error, not an answer."""
        fixture = self.fixture()
        k27 = REPO / 'tooling/k27'

        def python(*args, **env):
            result = subprocess.run([sys.executable, '-B', *map(str, args)], env=fixture.env | env, cwd=fixture.root, capture_output=True,
                                    text=True, timeout=60)
            return result.returncode, result.stdout + result.stderr
        load = ('import importlib.util, pathlib, sys; sys.path.insert(0, sys.argv[1]); '
                's = importlib.util.spec_from_file_location("m", sys.argv[1] + "/" + sys.argv[2]); m = importlib.util.module_from_spec(s); '
                's.loader.exec_module(m); print("answer", getattr(m, sys.argv[3])(pathlib.Path(sys.argv[4])))')
        for tool, function in (('k27_tree.py', 'find_sdk'), ('check-kext-imports.py', 'common_checkout'),
                               ('prepare-kext-sdk.py', 'private_destination')):
            with self.subTest(tool=tool):
                checkout = fixture.root / f'checkout-{function}'
                checkout.mkdir()
                target = checkout / 'sdk.tar' if function == 'private_destination' else checkout
                run = lambda: python('-c', load, k27, tool, function, target)
                self.assertIn('answer None', run()[1])                       # no checkout: that is an answer
                subprocess.run(['git', 'init', '-q', checkout], env=fixture.env, check=True)
                if function == 'private_destination':
                    self.assertIn('must be git-ignored', run()[1])
                else:
                    self.assertEqual(run()[0], 0)
                self.broken_tool(fixture, 'git', '', run, words=UNDECIDED)
        # Turnip on the host: an arm64e image is skipped in as many words, an unreadable one is not.
        executable(fixture.tools / 'xcrun', COMPILER.replace('exit 0', 'echo PASS'))
        executable(fixture.tools / 'lipo', '#!/bin/sh\necho arm64e\n')
        run = lambda: python(k27 / 'check-a830-abi-host.py', '--turnip', fixture.write('turnip', 'x'), '--out', fixture.root / 'hostsim')
        code, text = run()
        self.assertEqual(code, 0, text)
        self.assertIn('SKIP', text)
        self.broken_tool(fixture, 'lipo', '', run, words='lipo -archs')
        # The memory lint reads every source or fails.
        source = Path(fixture.write('lint/package/P/a.cpp', 'int x;\n'))
        run = lambda: python(k27 / 'check-driver-memory.py', '--root', fixture.root / 'lint', '--baseline', fixture.root / 'none.json')
        self.assertEqual(run()[0], 0, run()[1])
        source.chmod(0)
        code, text = run()
        self.assertNotEqual(code, 0, text)
        self.assertIn('a.cpp', text)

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
                          ("probe_copy name <(printf '1\\n2\\n3\\nab\\n') <(printf '1\\nAb\\n') s/a/A/ && echo same", 'same\nwent on\n'),
                          ("probe_copy name <(printf '1\\n2\\n3\\nab\\n\\n') <(printf '1\\nab\\n') || echo drifted", 'drifted\nwent on\n'),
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
                            ('if probe_copy name /no/such/a /no/such/b; then :; fi', ('cannot read /no/such/a',)),
                            ("if probe_copy name <(printf '1\\n2\\n3\\na\\n') /no/such/b; then :; fi", ('cannot read /no/such/b',)),
                            ('if probe_copy name /dev/null /dev/null; then :; fi', ('nothing to compare',)),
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
