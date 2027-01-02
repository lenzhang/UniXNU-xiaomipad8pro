#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for tooling/release/host-install/{install.sh,install.cmd} and pack-maint-release.py launcher staging."""
import contextlib
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import zipfile
from unittest import mock
import zlib

REPO = Path(__file__).resolve().parents[2]
HOST_INSTALL = REPO / 'tooling/release/host-install'
INSTALL_SH = HOST_INSTALL / 'install.sh'
INSTALL_CMD = HOST_INSTALL / 'install.cmd'


def load_module(name, relative):
    loader = importlib.machinery.SourceFileLoader(name, str(REPO / relative))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(name, loader))
    loader.exec_module(module)
    return module


maint = load_module('pack_maint_release_host_install_test', 'tooling/release/pack-maint-release.py')
prebuilt = maint.prebuilt

MOCK_FASTBOOT = """#!/usr/bin/env python3
import json
import os
import sys
from pathlib import Path

state_path = Path(os.environ['MOCK_FB_STATE'])
log_path = Path(os.environ['MOCK_FB_LOG'])
state = json.loads(state_path.read_text())
args = sys.argv[1:]

with log_path.open('a') as log:
    log.write(json.dumps(args) + '\\n')

serial = None
if len(args) >= 2 and args[0] == '-s':
    serial = args[1]
    args = args[2:]

if not args:
    sys.exit(1)

if args[0] == 'devices':
    for dev in state.get('devices', []):
        sys.stdout.write(f'{dev}\\tfastboot\\n')
    sys.exit(0)

if args[0] == 'getvar' and len(args) == 2:
    var = args[1]
    devs = state.get('props', {})
    props = devs.get(serial, devs.get('*', {}))
    if var in props:
        # Real fastboot prints getvar output to stderr.
        sys.stderr.write(f'{state.get("prefix", "")}{var}: {props[var]}\\n')
    else:
        sys.stderr.write(f'getvar:{var} FAILED (remote: unknown)\\n')
    sys.stderr.write('Finished. Total time: 0.001s\\n')
    sys.exit(0)

if args[0] == '--set-active=a':
    if state.get('set_active_fail'):
        sys.stderr.write('FAILED (remote: cannot set active slot)\\n')
        sys.exit(1)
    if not state.get('set_active_noop'):
        devs = state.get('props', {})
        target = serial if serial in devs else '*'
        devs.setdefault(target, {})['current-slot'] = 'a'
        state_path.write_text(json.dumps(state))
    sys.stderr.write('Setting current slot to \\'a\\' OKAY\\n')
    sys.exit(0)

if args[0] == 'boot' and len(args) == 2:
    if state.get('boot_fail'):
        sys.stderr.write('FAILED (remote: boot failed)\\n')
        sys.exit(1)
    sys.stderr.write(f'Booting OKAY ({args[1]})\\n')
    sys.exit(0)

sys.stderr.write(f'unexpected args: {args}\\n')
sys.exit(1)
"""


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


PWSH = os.environ.get('PIANO_PWSH') or shutil.which('pwsh')


class HostInstallTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='piano-host-install-')
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.dist = self.root / 'dist'
        self.dist.mkdir()
        self.script = self.dist / 'install.sh'
        shutil.copyfile(INSTALL_SH, self.script)
        self.script.chmod(0o755)
        self.image = self.dist / 'installer.img'
        self.image_bytes = b'ANDROID!synthetic-installer-image'
        self.image.write_bytes(self.image_bytes)
        self.write_sums(sha256_bytes(self.image_bytes))
        self.bin_dir = self.root / 'bin'
        self.bin_dir.mkdir()
        self.fastboot = self.bin_dir / 'fastboot'
        self.fastboot.write_text(MOCK_FASTBOOT)
        self.fastboot.chmod(0o755)
        self.state_path = self.root / 'fb-state.json'
        self.log_path = self.root / 'fb-log.jsonl'
        self.set_state({
            'devices': ['TESTDEV1'],
            'props': {'*': {'product': 'piano', 'unlocked': 'yes', 'current-slot': 'a'}},
        })

    def write_sums(self, digest, name='installer.img'):
        (self.dist / 'PREBUILT-SHA256SUMS').write_text(f'{digest}  {name}\n')

    def set_state(self, state):
        self.state_path.write_text(json.dumps(state))
        if self.log_path.exists():
            self.log_path.unlink()

    def read_log(self):
        if not self.log_path.exists():
            return []
        return [json.loads(line) for line in self.log_path.read_text().splitlines() if line]

    def run_sh(self, *args, env_override=None, include_fastboot=True):
        env = os.environ.copy()
        env.pop('ANDROID_SERIAL', None)
        # No test speaks to a tablet that happens to be connected to this computer.
        env['PIANO_USB_SERIAL_PORT'], env['PIANO_USB_WAIT_SECONDS'] = '/nonexistent/port', '0'
        env['MOCK_FB_STATE'] = str(self.state_path)
        env['MOCK_FB_LOG'] = str(self.log_path)
        if include_fastboot:
            env['PATH'] = f'{self.bin_dir}:{env.get("PATH", "")}'
        else:
            # Build a minimal PATH containing standard POSIX utilities but no fastboot binary.
            clean_bin = self.root / 'no-fb-bin'
            clean_bin.mkdir(exist_ok=True)
            for tool in ('sh', 'awk', 'sed', 'tr', 'dirname', 'basename', 'shasum', 'sha256sum', 'cat', 'pwd', 'env', 'python3', 'dd'):
                found = shutil.which(tool)
                if found:
                    link = clean_bin / tool
                    if not link.exists():
                        link.symlink_to(found)
            env['PATH'] = str(clean_bin)
        if env_override:
            env.update(env_override)
        return subprocess.run(
            ['sh', str(self.script), *args],
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

    def test_01_help(self):
        result = self.run_sh('--help', include_fastboot=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        for token in ('Xiaomi Pad 8 Pro (piano)', '--serial', '--image', '--cache-dir', '--prefetch',
                      '--prefetch-apple', '--prefetch-only', '--no-usb-cache', '--usb-port',
                      '--fix-slot-a', '--skip-sha256', 'ANDROID_SERIAL'):
            self.assertIn(token, result.stdout)
        self.assertEqual(self.read_log(), [])

    def test_02_missing_fastboot_and_adjacent_platform_tools(self):
        missing = self.run_sh(include_fastboot=False)
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn('brew install android-platform-tools', missing.stderr)

        pt_dir = self.dist / 'platform-tools'
        pt_dir.mkdir()
        adj_fb = pt_dir / 'fastboot'
        adj_fb.write_text(MOCK_FASTBOOT)
        adj_fb.chmod(0o755)
        present = self.run_sh(include_fastboot=False)
        self.assertEqual(present.returncode, 0, present.stdout + present.stderr)
        self.assertIn(['-s', 'TESTDEV1', 'boot', str(self.image)], self.read_log())

    def test_02b_a_computer_without_fastboot_fetches_googles_own(self):
        """W-528: curl and unzip stand in; the address is Google's, the tool lands beside the script and the run goes on with it."""
        tools = self.root / 'fetch-bin'
        tools.mkdir()
        google = self.root / 'google.zip'
        with zipfile.ZipFile(google, 'w') as z:
            z.writestr('platform-tools/fastboot', MOCK_FASTBOOT.replace('import', 'import sys\nif sys.argv[1:] == ["--version"]:\n    sys.exit(0)\nimport', 1))
        said = self.root / 'url.txt'
        for name, text in (('curl', f'#!/bin/sh\nwhile [ $# -gt 1 ]; do [ "$1" = -o ] && o=$2; shift; done\nprintf %s "$1" > {said}\ncat {google} > "$o"\n'),
                           ('uname', '#!/bin/sh\n[ "$1" = -s ] && echo Linux || echo ${FAKE_MACHINE:-x86_64}\n')):
            (tools / name).write_text(text)
            (tools / name).chmod(0o755)
        for name in ('rm', 'mkdir', 'chmod', 'mv'):
            (tools / name).symlink_to(shutil.which(name))
        self.run_sh(include_fastboot=False)                       # makes the PATH without fastboot
        env = {'PATH': f'{tools}:{self.root / "no-fb-bin"}'}
        other = self.run_sh(include_fastboot=False, env_override=dict(env, FAKE_MACHINE='aarch64'))
        self.assertNotEqual(other.returncode, 0)                  # Google has none for this machine: the advice, no download
        self.assertFalse(said.exists())
        self.assertIn('apt install', other.stderr)
        run = self.run_sh(include_fastboot=False, env_override=env)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(said.read_text(), 'https://dl.google.com/android/repository/platform-tools-latest-linux.zip')
        self.assertTrue((self.dist / 'platform-tools/fastboot').is_file())
        self.assertFalse((self.dist / 'platform-tools.part').exists())
        self.assertIn(['-s', 'TESTDEV1', 'boot', str(self.image)], self.read_log())
        google.write_bytes(b'not a zip')                          # a broken download leaves nothing behind
        shutil.rmtree(self.dist / 'platform-tools')
        broken = self.run_sh(include_fastboot=False, env_override=env)
        self.assertNotEqual(broken.returncode, 0)
        self.assertIn('fastboot was not found', broken.stderr)
        self.assertEqual([p.name for p in self.dist.glob('platform-tools*')], [])

    def test_03_missing_image(self):
        self.image.unlink()
        result = self.run_sh()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('installer.img', result.stderr)
        self.assertEqual(self.read_log(), [])

    def test_04_sha256_mismatch_missing_entry_and_skip(self):
        self.write_sums('0' * 64)
        bad = self.run_sh()
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn('SHA-256 校验失败', bad.stderr)
        self.assertIn('重新下载', bad.stderr)
        self.assertEqual(self.read_log(), [])

        self.write_sums(sha256_bytes(self.image_bytes), name='other.bin')
        missing_entry = self.run_sh()
        self.assertNotEqual(missing_entry.returncode, 0)
        self.assertIn('未找到 installer.img', missing_entry.stderr)
        self.assertEqual(self.read_log(), [])

        self.write_sums('0' * 64)
        skipped = self.run_sh('--skip-sha256')
        self.assertEqual(skipped.returncode, 0, skipped.stdout + skipped.stderr)
        self.assertIn(['-s', 'TESTDEV1', 'boot', str(self.image)], self.read_log())

    def test_04b_the_start_and_every_failure_say_which_release_it_is(self):
        """W-643: a photo of the window is enough. The build is the one the tablet's screen shows."""
        label = 'v1.3.12-rc1 build 0a1b2c3'
        self.image.write_bytes(b'ANDROID!'.ljust(64, b'\0') + b'piano.installer=1 piano.initrd_sha256=' + b'0a1b2c3d' * 8 + b' quiet\0' + bytes(8192))
        cache = self.dist / 'cache'
        cache.mkdir()
        (cache / 'prebuilt-manifest.json').write_text(json.dumps({'archives': {'kernel': {'bytes': 1}}, 'version': '1.3.12-rc1'}, indent=2))
        self.assertIn(label, self.run_sh('--help').stdout.splitlines()[1])
        for devices, args in ((['TESTDEV1'], ()), (['TESTDEV1', 'TESTDEV2'], ('--skip-sha256',)), ([], ('--skip-sha256',))):
            self.set_state({'devices': devices, 'props': {'*': {'product': 'piano', 'unlocked': 'yes', 'current-slot': 'a'}}})
            failed = self.run_sh('--no-prefetch', *args)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(label, failed.stdout.splitlines()[1])
            self.assertEqual(failed.stderr.splitlines()[-1], f'       版本 Version: {label}')
        (cache / 'prebuilt-manifest.json').unlink()
        self.assertTrue(self.run_sh('--no-prefetch').stderr.endswith('版本 Version: build 0a1b2c3\n'))
        self.image.unlink()   # nothing to read it from: no line, and no error of its own
        self.assertNotIn('Version', self.run_sh().stderr)
        text = INSTALL_CMD.read_text('utf-8')
        self.assertIn('\n:cleanup\nif not "%EXIT_CODE%"=="0" call :print_release\n', text)
        self.assertIn('\n:print_banner\ncall :find_release\n', text)
        self.assertIn("'prebuilt-manifest.json')))).version", text)
        self.assertIn('piano\\.initrd_sha256=([0-9a-f]{7})', text)

    def test_05_zero_devices(self):
        self.set_state({'devices': [], 'props': {}})
        result = self.run_sh()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('电源键', result.stderr)
        self.assertIn('音量下', result.stderr)
        self.assertIn('Fastboot', result.stderr)

    def test_06_multiple_devices_and_serial_selection(self):
        self.set_state({
            'devices': ['SER_A', 'SER_B'],
            'props': {
                'SER_A': {'product': 'other', 'unlocked': 'no', 'current-slot': 'b'},
                'SER_B': {'product': 'piano', 'unlocked': 'yes', 'current-slot': 'a'},
            },
        })
        ambiguous = self.run_sh()
        self.assertNotEqual(ambiguous.returncode, 0)
        self.assertIn('SER_A', ambiguous.stderr)
        self.assertIn('SER_B', ambiguous.stderr)
        self.assertIn('-s <serial>', ambiguous.stderr)

        with_flag = self.run_sh('-s', 'SER_B')
        self.assertEqual(with_flag.returncode, 0, with_flag.stdout + with_flag.stderr)
        self.assertIn(['-s', 'SER_B', 'boot', str(self.image)], self.read_log())

        self.log_path.unlink()
        with_env = self.run_sh(env_override={'ANDROID_SERIAL': 'SER_B'})
        self.assertEqual(with_env.returncode, 0, with_env.stdout + with_env.stderr)
        self.assertIn(['-s', 'SER_B', 'boot', str(self.image)], self.read_log())

        missing_serial = self.run_sh('--serial', 'NO_SUCH_DEV')
        self.assertNotEqual(missing_serial.returncode, 0)

    def test_07_wrong_product(self):
        self.set_state({
            'devices': ['TESTDEV1'],
            'props': {'*': {'product': 'marble', 'unlocked': 'yes', 'current-slot': 'a'}},
        })
        result = self.run_sh()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('marble', result.stderr)
        self.assertFalse(any('boot' in entry for entry in self.read_log()))

    def test_08_locked_bootloader(self):
        self.set_state({
            'devices': ['TESTDEV1'],
            'props': {'*': {'product': 'piano', 'unlocked': 'no', 'current-slot': 'a'}},
        })
        result = self.run_sh()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Bootloader', result.stderr)
        self.assertIn('解锁', result.stderr)
        self.assertFalse(any('boot' in entry for entry in self.read_log()))

    def test_08b_a_value_fastboot_does_not_give_is_left_to_the_tablet(self):
        whole = {'product': 'piano', 'unlocked': 'yes', 'current-slot': 'a'}
        for missing in (('product',), ('unlocked',), ('current-slot',), tuple(whole)):
            with self.subTest(missing=missing):
                self.set_state({'devices': ['TESTDEV1'],
                                'props': {'*': {key: value for key, value in whole.items() if key not in missing}}})
                result = self.run_sh()
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(result.stderr.count('[警告] fastboot 没有返回') + result.stderr.count('[警告] 没有读到'), len(missing))
                self.assertIn(['-s', 'TESTDEV1', 'boot', str(self.image)], self.read_log())
        text = INSTALL_CMD.read_text()
        for name in ('PRODUCT_RAW', 'UNLOCKED_RAW', 'SLOT'):
            self.assertIn(f'if not defined {name} ', text)

    def test_09_slot_b_refused_and_fix_slot_a(self):
        import pty
        self.set_state({
            'devices': ['TESTDEV1'],
            'props': {'*': {'product': 'piano', 'unlocked': 'yes', 'current-slot': 'b'}},
        })
        refused = self.run_sh()
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn('./install.sh --fix-slot-a', refused.stderr)
        self.assertIn('fastboot --set-active=a', refused.stderr)
        self.assertIn('fastboot --set-active=b && fastboot reboot', refused.stderr)
        self.assertIn('fastboot reboot', refused.stderr)
        self.assertNotIn('[y/N]', refused.stdout + refused.stderr)
        self.assertFalse(any(entry[-1] == '--set-active=a' for entry in self.read_log()))
        self.assertFalse(any('boot' in entry for entry in self.read_log()))

        # Even on an interactive TTY sending "y\n", install.sh must NOT prompt [y/N] or switch slots without --fix-slot-a.
        master, slave = pty.openpty()
        try:
            os.write(master, b'y\n')
            env = os.environ.copy()
            env.pop('ANDROID_SERIAL', None)
            env['MOCK_FB_STATE'] = str(self.state_path)
            env['MOCK_FB_LOG'] = str(self.log_path)
            env['PATH'] = f'{self.bin_dir}:{env.get("PATH", "")}'
            tty_refused = subprocess.run(
                ['sh', str(self.script)], env=env, stdin=slave,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=10,
            )
        finally:
            os.close(slave)
            os.close(master)
        self.assertNotEqual(tty_refused.returncode, 0)
        self.assertNotIn('[y/N]', tty_refused.stdout + tty_refused.stderr)
        self.assertFalse(any(entry[-1] == '--set-active=a' for entry in self.read_log()))

        # Leading underscore `_b` with --fix-slot-a switches to `a`, re-verifies, and boots.
        self.set_state({
            'devices': ['TESTDEV1'],
            'props': {'*': {'product': 'piano', 'unlocked': 'yes', 'current-slot': '_b'}},
        })
        fixed = self.run_sh('--fix-slot-a')
        self.assertEqual(fixed.returncode, 0, fixed.stdout + fixed.stderr)
        log = self.read_log()
        self.assertIn(['-s', 'TESTDEV1', '--set-active=a'], log)
        self.assertIn(['-s', 'TESTDEV1', 'boot', str(self.image)], log)

        # If --set-active=a does not actually switch to `a`, abort before boot.
        self.set_state({
            'devices': ['TESTDEV1'],
            'set_active_noop': True,
            'props': {'*': {'product': 'piano', 'unlocked': 'yes', 'current-slot': 'b'}},
        })
        failed_verify = self.run_sh('--fix-slot-a')
        self.assertNotEqual(failed_verify.returncode, 0)
        self.assertFalse(any('boot' in entry for entry in self.read_log()))

    def test_09b_slot_a_with_an_unfinished_update_is_not_made_active(self):
        stop = 'Slot A holds an unfinished system update. Nothing was written to the tablet: run fastboot reboot to start HyperOS'
        whole = {'product': 'piano', 'unlocked': 'yes', 'current-slot': 'b'}
        for given, stopped in (({'slot-unbootable:a': 'yes'}, True), ({'slot-unbootable:a': 'YES '}, True), ({'slot-unbootable:a': 'no'}, False),
                               ({'slot-unbootable:a': ''}, False), ({}, False)):
            for prefix in ('', '(bootloader) '):
                with self.subTest(given=given, prefix=prefix):
                    self.set_state({'devices': ['TESTDEV1'], 'prefix': prefix, 'props': {'*': {**whole, **given}}})
                    result = self.run_sh('--fix-slot-a')
                    log = self.read_log()
                    self.assertIn(['-s', 'TESTDEV1', 'getvar', 'slot-unbootable:a'], log)
                    self.assertEqual((result.returncode != 0, stop in result.stderr), (stopped, stopped), result.stderr)
                    self.assertEqual([['-s', 'TESTDEV1', *words] in log for words in (['--set-active=a'], ['boot', str(self.image)])],
                                     [not stopped] * 2)
        # It is asked only where the slot is about to be changed.
        for props, args in ((whole, ()), ({**whole, 'current-slot': 'a'}, ('--fix-slot-a',))):
            self.set_state({'devices': ['TESTDEV1'], 'props': {'*': {**props, 'slot-unbootable:a': 'yes'}}})
            self.run_sh(*args)
            self.assertNotIn(['-s', 'TESTDEV1', 'getvar', 'slot-unbootable:a'], self.read_log())
        text = INSTALL_CMD.read_bytes().decode('utf-8').replace('\r\n', '\n')
        steps = ['\n:do_set_slot_a\n', 'call :getvar slot-unbootable:a A_UNBOOTABLE\nif /i "%A_UNBOOTABLE%"=="yes" (\n', stop,
                 '    goto :cleanup\n)\n', '" --set-active=a >"%TMP_OUT%"']
        at = [0]
        for step in steps:
            at.append(text.index(step, at[-1]))
        # fastboot's answer is cut at the first colon, which is inside this name.
        self.assertIn('if /i "%GVL_K%:%GVL_V:~0,1%"=="%GV_KEY%" goto :gv_slot_value\n', text)

    def test_09c_both_scripts_say_that_any_update_moves_hyperos_to_slot_a(self):
        self.set_state({'devices': ['TESTDEV1'], 'props': {'*': {'product': 'piano', 'unlocked': 'yes', 'current-slot': 'b'}}})
        for name, said in (('install.sh', self.run_sh().stderr), ('install.cmd', INSTALL_CMD.read_text('utf-8'))):
            for words in ('any update moves it to slot A', 'only when no update is offered', 'Wait 5 minutes on the desktop, then run this again',
                          '任何一次更新都会把 HyperOS 换到 A 槽；没有新版本时才本地刷入完整包', '在桌面等 5 分钟，再运行本脚本'):
                self.assertIn(words, said, name)

    def test_10_happy_path_and_custom_image(self):
        alt_dir = self.root / 'alt'
        alt_dir.mkdir()
        alt_img = alt_dir / 'installer.img'
        alt_data = b'ANDROID!custom-location-image'
        alt_img.write_bytes(alt_data)
        (alt_dir / 'PREBUILT-SHA256SUMS').write_text(f'{sha256_bytes(alt_data)}  installer.img\n')

        self.set_state({
            'devices': ['TESTDEV1'],
            'props': {'*': {'product': 'Piano', 'unlocked': 'yes', 'current-slot': '_a'}},
        })
        result = self.run_sh('--image', str(alt_img))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('维护环境仅在内存中启动，不改写分区', result.stdout)
        self.assertIn(['-s', 'TESTDEV1', 'boot', str(alt_img)], self.read_log())

    def test_11_install_cmd_structure_and_syntax_checks(self):
        raw = INSTALL_CMD.read_bytes()
        self.assertIn(b'\r\n', raw, 'install.cmd should use CRLF line endings')
        self.assertNotIn(b'\n', raw.replace(b'\r\n', b''), 'install.cmd has bare LF line endings')
        text = raw.decode('utf-8')
        for required in (
            'chcp 65001 >nul',
            r'platform-tools\fastboot.exe',
            'PREBUILT-SHA256SUMS',
            'Get-FileHash',
            'certutil',
            'ANDROID_SERIAL',
            '--serial',
            '--image',
            '--cache-dir',
            '--prefetch',
            '--prefetch-apple',
            '--prefetch-only',
            '--no-usb-cache',
            '--usb-port',
            '--log',
            '--fix-slot-a',
            '--skip-sha256',
            '--help',
            'product',
            'piano',
            'unlocked',
            'current-slot',
            '--set-active=a',
            'boot',
            'Zadig',
        ):
            self.assertIn(required, text)

        lines = text.splitlines()
        labels = set()
        targets = set()
        paren_depth = 0
        for lineno, line in enumerate(lines, 1):
            stripped = line.strip()
            if not stripped or re.match(r'^rem\b', stripped, re.I) or stripped.startswith('::'):
                continue
            if m := re.fullmatch(r':([A-Za-z_][A-Za-z0-9_]*)', stripped):
                labels.add(m[1].lower())
                continue
            for m in re.finditer(r'\b(?:goto|call)\s+:([A-Za-z_][A-Za-z0-9_]*)', stripped, re.I):
                target = m[1].lower()
                if target != 'eof':
                    targets.add(target)
            # Check balanced double quotes outside `%` expansion artifacts (`%NAME:"=%` takes the quotes out of NAME).
            stripped = stripped.replace(':"=%', ':=%')
            self.assertEqual(stripped.count('"') % 2, 0, f'unbalanced quotes on line {lineno}: {line}')
            # Track unquoted, unescaped parentheses for batch block sanity.
            in_quote = False
            i = 0
            while i < len(stripped):
                ch = stripped[i]
                if ch == '^' and not in_quote and i + 1 < len(stripped):
                    i += 2
                    continue
                if ch == '"':
                    in_quote = not in_quote
                elif not in_quote:
                    if ch == '(':
                        # `echo(` is cmd.exe idiom for printing a line without trailing space ambiguity, not a block.
                        if not re.search(r'\becho$', stripped[:i], re.I):
                            paren_depth += 1
                    elif ch == ')':
                        paren_depth -= 1
                        self.assertGreaterEqual(paren_depth, 0, f'extra ) on line {lineno}: {line}')
                i += 1
        self.assertEqual(paren_depth, 0, 'unbalanced parentheses in install.cmd')
        self.assertEqual(sorted(targets - labels), [], 'undefined goto/call label targets in install.cmd')

    def test_11a_install_cmd_keeps_the_window_of_a_double_click_open(self):
        # A user's report: "install.cmd flashes and is gone". The window of a double click closed with the error in it.
        text = INSTALL_CMD.read_text('utf-8')
        head, main = text.split('\n:main\n', 1)
        start = head.index('if defined PIANO_INSTALL_UTF8 goto :utf8')
        for part in ('set "STARTED_BY=%CMDCMDLINE:"=%"', 'set "PIANO_INSTALL_PAUSE=1"', 'cmd.exe /d /c ""%~f0" %*"', 'endlocal & exit /b %ERRORLEVEL%',
                     ':utf8', 'if not defined PIANO_INSTALL_PAUSE goto :main', 'cmd.exe /d /c ""%~f0""', 'set "EXIT_CODE=%ERRORLEVEL%"', 'pause >nul',
                     'endlocal & exit /b %EXIT_CODE%'):
            self.assertGreater(head.index(part, start), start, part)
            start = head.index(part, start)
        # cmd counts the bytes of a line with the code page it was started in, 936 on a Chinese Windows: `install.cmd --help` ran halves of
        # its own lines as commands there. Up to the cmd that is started in UTF-8 a line must be ASCII.
        self.assertTrue(text[:text.index('\n:utf8\n')].isascii())
        self.assertNotIn('pause', main)
        # The files missing beside a script started inside the zip are named before anything is looked for or fetched.
        self.assertLess(main.index('call :say_no_image'), main.index("'where fastboot.exe"))
        self.assertLess(main.index("'where fastboot.exe"), main.index('call :fetch_fastboot'))
        self.assertIn('https://dl.google.com/android/repository/platform-tools-latest-windows.zip', main)

    def test_11b_no_bare_path_in_a_block_of_install_cmd(self):
        # cmd puts a variable's text in before it looks for the closing bracket: "...\\UniXNU (1)\\installer.img" ended the block there.
        depth, bare = 0, []
        for line in (HOST_INSTALL / 'install.cmd').read_text('utf-8').splitlines():
            if line.startswith('::') or re.match(r'\s*rem\b', line):
                continue
            code = re.sub(r'\^[()]', '', re.sub(r'"[^"]*"', '""', line))
            if depth and re.search(r'%(IMAGE|IMG_DIR|CACHE_DIR|SUMS_FILE|FASTBOOT|PY_CMD|SCRIPT_DIR|TMP_OUT)%', code):
                bare.append(line.strip())
            depth += bool(re.search(r'\(\s*$', code)) - bool(re.match(r'\s*\)', code))
        self.assertEqual(depth, 0)
        self.assertEqual(bare, [])

    def test_11c_no_block_of_install_cmd_reads_what_it_has_just_set(self):
        # cmd puts the values of a whole block in before it runs the first line of it: the trimmed "piano" was still " piano", another tablet.
        depth, changed, stale = 0, set(), []
        for line in INSTALL_CMD.read_text('utf-8').splitlines():
            if line.startswith('::') or re.match(r'\s*rem\b', line):
                continue
            if depth:
                stale += [line.strip() for name in changed if re.search(f'%{name}(:[^%]*)?%', line)]
                changed |= {name for found in re.findall(r'\bset "(\w+)=|call :trim (\w+)|call :getvar \S+ (\w+)', line) for name in found if name}
            code = re.sub(r'\^[()]', '', re.sub(r'"[^"]*"', '""', line))
            depth += bool(re.search(r'\(\s*$', code)) - bool(re.match(r'\s*\)', code))
            changed = changed if depth else set()
        self.assertEqual(stale, [])

    def test_11e_the_answers_of_fastboot_do_not_end_install_cmd_or_make_the_tablet_another_one(self):
        # Tried on Windows 11 (GitHub #62): "%V:~0,1%" of an empty V is no first letter but a syntax error, which ends the script, and a
        # control character after the name made "piano" another tablet.
        text = INSTALL_CMD.read_text('utf-8')
        reading = text[text.index('\n:parse_gv_line\n'):text.index('\n:gv_slot_value\n')]
        self.assertLess(reading.index('if not defined GVL_V goto :eof'), reading.index('%GVL_V:~'))
        for name, value in (('product', 'piano'), ('unlocked', 'yes')):
            self.assertIn(f'findstr /i /r /c:"{name}:.*{value}" "%TMP_OUT%" >nul\nif errorlevel 1 (\n', text)
        self.assertNotRegex(text, r'"%(PRODUCT_RAW|UNLOCKED_RAW|SLOT)%"==')

    def test_11d_only_these_labels_of_install_cmd_are_reached_from_the_line_above(self):
        """The batch part does not run here. A block put between a step and the label of the next one would take every start along."""
        reached, before = [], ''
        for line in map(str.strip, INSTALL_CMD.read_text('utf-8').splitlines()):
            if not line or line.startswith('::') or line.lower().startswith('rem '):
                continue
            if line.startswith(':') and not re.match(r'(?:endlocal & )?(?:goto|exit)\b', before, re.I):
                reached.append(line[1:])
            before = line
        self.assertEqual(reached, ['start_utf8', 'parse_args', 'step3', 'product_ok', 'unlocked_ok', 'slot_switch_failed', 'slot_done', 'started',
                                   'uefi_prefetch_try', 'trim_l', 'trim_r', 'trim_done'])
        text = INSTALL_CMD.read_text('utf-8')
        self.assertIn('\nset "SELECTED_SERIAL=%FIRST_SERIAL%"\ngoto :device_ok\n', text)

    def test_12_pack_maint_release_copies_launchers_without_adding_to_sums(self):
        dist = self.root / 'packed'
        dist.mkdir()
        work = self.root / 'work'
        work.mkdir()
        for name in prebuilt.ARCHIVE_NAMES.values():
            (dist / name).write_bytes(name.encode())
        (work / prebuilt.INSTALLER_NAME).write_bytes(b'ANDROID!mock-installer')

        def fake_run(cmd, check=True, **_kwargs):
            self.assertTrue(str(cmd[1]).endswith('build-environment'))
            return subprocess.CompletedProcess(cmd, 0)

        with mock.patch.object(maint.subprocess, 'run', side_effect=fake_run):
            maint.installer(dist, self.root, work, '0' * 40)

        self.assertEqual((dist / 'install.sh').read_bytes(), INSTALL_SH.read_bytes())
        self.assertEqual((dist / 'install.cmd').read_bytes(), INSTALL_CMD.read_bytes())
        self.assertEqual((dist / 'install.sh').stat().st_mode & 0o777, 0o755)
        self.assertEqual((dist / 'install.cmd').stat().st_mode & 0o777, 0o644)

        sums_lines = (dist / prebuilt.SUMS_NAME).read_text().splitlines()
        listed = [line.split('  ', 1)[1] for line in sums_lines]
        self.assertEqual(
            set(listed),
            {prebuilt.MANIFEST_NAME, *prebuilt.ARCHIVE_NAMES.values(), prebuilt.INSTALLER_NAME},
        )
        self.assertNotIn('install.sh', listed)
        self.assertNotIn('install.cmd', listed)
        manifest = json.loads((dist / prebuilt.MANIFEST_NAME).read_text())
        self.assertEqual(len(manifest['remote_apple']), 4)

    def test_13_host_prefetch_only_verifies_release_uefi_packs_and_apple_cache(self):
        import http.server
        import lzma
        import runpy
        import struct
        import tarfile
        import threading

        env_mod = runpy.run_path(str(REPO / 'tooling/installer/build-environment'))
        hook_mod = runpy.run_path(str(REPO / 'tooling/installer/boot-hook.py'))

        uefi_blob = b'uefi-driver-ffs-payload-' * 16
        uefi_sha = sha256_bytes(uefi_blob)
        pack_blob = b'enhancement-pack-targz-' * 16
        pack_sha = sha256_bytes(pack_blob)
        pack_meta = json.dumps({'name': 'directmetal', 'pack_sha256': pack_sha}).encode('utf-8')
        pack_meta_sha = sha256_bytes(pack_meta)

        served = {}
        server = http.server.ThreadingHTTPServer(
            ('127.0.0.1', 0),
            type('H', (http.server.BaseHTTPRequestHandler,), {
                'do_GET': lambda h: (
                    h.send_response(200) if h.path in served else h.send_error(404),
                    h.send_header('Content-Length', str(len(served[h.path]))) if h.path in served else None,
                    h.end_headers() if h.path in served else None,
                    h.wfile.write(served[h.path]) if h.path in served else None,
                ),
                'log_message': lambda *a: None,
            }),
        )
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        base_url = f'http://127.0.0.1:{server.server_port}'

        recipe = {
            'sources': {'piano-uefi': f'{base_url}/uefi-src', 'stock': 'tablet://stock'},
            'files': [
                {'source': 'piano-uefi', 'path': 'Drivers/Test.ffs', 'sha256': uefi_sha, 'bytes': len(uefi_blob)},
                {'source': 'stock', 'path': 'xbl_config.elf', 'sha256': 'b' * 64, 'bytes': 32},
            ],
        }
        setup_tar = io.BytesIO()
        recipe_raw = json.dumps(recipe).encode('utf-8')
        with tarfile.open(fileobj=setup_tar, mode='w') as tar:
            ti = tarfile.TarInfo('setup/uefi.recipe.json')
            ti.size = len(recipe_raw)
            tar.addfile(ti, io.BytesIO(recipe_raw))
        setup_zst = subprocess.check_output(['zstd', '-1', '-q', '-c'], input=setup_tar.getvalue())

        release_files = {
            'prebuilt-manifest.json': json.dumps({'version': '1.2.0'}).encode('utf-8'),
            'piano-prebuilt-kernel.tar.zst': b'kernel-zst-data',
            'piano-prebuilt-kexts.tar.zst': b'kexts-zst-data',
            'piano-prebuilt-setup.tar.zst': setup_zst,
            'piano-prebuilt-userland.tar.zst': b'userland-zst-data',
        }
        for name, data in release_files.items():
            served[f'/rel/{name}'] = data
        served['/uefi-src/Drivers/Test.ffs'] = uefi_blob
        served['/packs/directmetal.manifest.json'] = pack_meta
        served['/packs/directmetal-1.0.tar.gz'] = pack_blob

        apple_mirror = self.root / 'apple-mirror/26C91'
        (apple_mirror / 'keys').mkdir(parents=True)
        apple_members = []
        for comp in ('OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS',
                     'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache', 'KernelCache'):
            fn = f'{comp.replace(",", "_")}.aea' if 'OS' in comp else f'{comp.replace(",", "_")}.im4p'
            data = f'apple-payload-{comp}'.encode('utf-8')
            (apple_mirror / fn).write_bytes(data)
            if fn.endswith('.aea'):
                (apple_mirror / 'keys' / f'{fn}.fcs.pem').write_bytes(f'PEM-{comp}'.encode('utf-8'))
            apple_members.append({'component': comp, 'file': fn, 'path': fn,
                                  'size': len(data), 'sha256': sha256_bytes(data), 'crc32': '00000000'})

        sums_embedded = ''.join(f'{sha256_bytes(v)}  {k}\n' for k, v in release_files.items()).encode('utf-8')
        feeds_toml = (
            '[[pack]]\n'
            'name = "directmetal"\n'
            f'manifest_url = "{base_url}/packs/directmetal.manifest.json"\n'
            f'archive_url = "{base_url}/packs/directmetal-1.0.tar.gz"\n'
            f'manifest_sha256 = "{pack_meta_sha}"\n'
            f'pack_sha256 = "{pack_sha}"\n'
        ).encode('utf-8')
        pins_json = json.dumps({
            'ipsw': {'build': '26C91', 'url': 'https://updates.cdn-apple.com/test.ipsw', 'size': 100, 'server_sha256': 's'},
            'members': apple_members,
        }).encode('utf-8')

        cpio_root = self.root / 'cpio_root'
        embedded_map = {
            'init': b'#!/bin/sh\n',
            'opt/piano/release.json': json.dumps({'version': '1.2.0', 'assets': f'{base_url}/rel'}).encode('utf-8'),
            'opt/piano/prebuilt.sha256': sums_embedded,
            'opt/piano/src/feeds.toml': feeds_toml,
            'opt/piano/src/tooling/repro/pins.json': pins_json,
        }
        for rel, data in embedded_map.items():
            p = cpio_root / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
        cpio_file = self.root / 'initramfs.cpio'
        env_mod['newc'](cpio_root, cpio_file)
        img_bytes = hook_mod['write_v2_boot'](
            b'kernel', lzma.compress(cpio_file.read_bytes(), check=lzma.CHECK_CRC32),
            b'dtb', b'', 0, env_mod['ADDRESSES'],
        )
        self.image.write_bytes(img_bytes)
        self.write_sums(sha256_bytes(img_bytes))

        res = self.run_sh('--prefetch-only', '--prefetch-apple', include_fastboot=False,
                          env_override={'PIANO_HOST_APPLE_MIRROR': str(self.root / 'apple-mirror')})
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        cache_dir = self.dist / 'cache'
        for name, data in release_files.items():
            self.assertEqual((cache_dir / name).read_bytes(), data)
        self.assertEqual((cache_dir / 'uefi' / uefi_sha).read_bytes(), uefi_blob)
        self.assertEqual((cache_dir / 'directmetal-1.0.tar.gz').read_bytes(), pack_blob)
        self.assertEqual((cache_dir / 'apple/26C91/OS.aea').read_bytes(), b'apple-payload-OS')
        self.assertEqual((cache_dir / 'apple/26C91/keys/OS.aea.fcs.pem').read_bytes(), b'PEM-OS')
        self.assertTrue((cache_dir / 'CACHE-SHA256SUMS').is_file())

        # Corrupting a served archive fails SHA-256 verification cleanly.
        served['/rel/piano-prebuilt-kernel.tar.zst'] = b'tampered-bytes'
        bad_cache = self.root / 'bad-cache'
        bad = self.run_sh('--prefetch-only', '--cache-dir', str(bad_cache), include_fastboot=False,
                          env_override={'PIANO_HOST_APPLE_MIRROR': str(self.root / 'apple-mirror')})
        self.assertNotEqual(bad.returncode, 0)
        self.assertFalse((bad_cache / 'piano-prebuilt-kernel.tar.zst').exists())

    def test_14_usb_cache_handoff_over_pty_to_installer_server(self):
        cache_dir = self.dist / 'cache'
        (cache_dir / 'uefi').mkdir(parents=True)
        k_data = b'usb-pushed-kernel-' * 1024
        u_data = b'usb-pushed-uefi-' * 256
        u_sha = sha256_bytes(u_data)
        (cache_dir / 'piano-prebuilt-kernel.tar.zst').write_bytes(k_data)
        (cache_dir / 'uefi' / u_sha).write_bytes(u_data)
        (cache_dir / 'corrupt.tar.zst').write_bytes(b'corrupted-local-file')
        (cache_dir / 'PREBUILT-SHA256SUMS').write_text(
            f'{sha256_bytes(self.image_bytes)}  installer.img\n'
            f'{sha256_bytes(k_data)}  piano-prebuilt-kernel.tar.zst\n'
            f'{"f" * 64}  corrupt.tar.zst\n'
        )

        remote_run, slave_name = self.tablet(log='TOUCH state: ok\n')
        res = self.run_sh(
            '--usb-port', slave_name,
            env_override={
                'PIANO_REMOTE_RUN_DIR': str(remote_run),
                'PIANO_USB_WAIT_SECONDS': '5',
            },
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn('100% SHA-256 校验通过', res.stdout)
        self.assertEqual((remote_run / 'piano/cache/installer.img').read_bytes(), self.image_bytes)
        self.assertEqual((remote_run / 'piano/cache/piano-prebuilt-kernel.tar.zst').read_bytes(), k_data)
        self.assertEqual((remote_run / 'piano/cache/uefi' / u_sha).read_bytes(), u_data)
        self.assertFalse((remote_run / 'piano/cache/corrupt.tar.zst').exists())
        self.assertTrue((remote_run / 'piano/cache/CACHE-READY').is_file())
        for _ in range(30):
            if (remote_run / 'piano/host-cache-done').exists():
                break
            time.sleep(0.05)
        self.assertTrue((remote_run / 'piano/host-cache-done').is_file())
        self.assertFalse((remote_run / 'installer-host').exists())
        self.assertEqual(self.saved_log(), 'TOUCH state: ok\n')

    def tablet(self, old=False, log=None):
        """installer-server at the other end of a serial port, as the tablet runs it: (its /run, the port). OLD: one from before the L commands and
        installer-log. LOG: what installer-log prints there."""
        import pty

        run = self.root / 'remote_run'
        (run / 'piano').mkdir(parents=True)
        (run / 'uptime').write_text('42.10 0.00\n')
        (run / 'piano/abl-cmdline').write_text('androidboot.serialno=TESTDEV1 x=1\n')
        if log is not None:
            (run / 'log.txt').write_text(log)
            (run / 'installer-log').write_text(f'#!/bin/sh\ncat {run}/log.txt\n')
            (run / 'installer-log').chmod(0o755)
        text = (REPO / 'tooling/installer/server').read_text()
        if old:
            text, lines = re.subn(r'(?m)^ *L\[0-9\]\*\).*\n', '', text)
            self.assertEqual(lines, 1)
        here = (f's#/bin/installer-log#{run}/installer-log#; s#then installer-log#then {run}/installer-log#; '
                f's#cd /run/piano#cd {run}/piano#; s#"/run/piano/abl#"{run}/piano/abl#; s#/opt/piano/src#{REPO}#')
        for what, to in (('export PATH=/usr/sbin:/usr/bin:/bin LC_ALL=C', 'export LC_ALL=C'), ('/run/', f'{run}/'),
                         ('</proc/uptime', f'<{run}/uptime'), ('-c "$command"', f'-c "$(printf %s "$command" | sed \'{here}\')"')):
            self.assertIn(what, text)
            text = text.replace(what, to)
        script = self.root / 'test-server.sh'
        script.write_text(text)
        master, slave = pty.openpty()
        name = os.ttyname(slave)
        server = subprocess.Popen(['sh', str(script)], stdin=master, stdout=master, stderr=subprocess.DEVNULL, close_fds=True)

        def over():
            server.terminate()
            os.close(slave)
            os.close(master)
            server.wait(timeout=5)
        self.addCleanup(over)
        return run, name

    def saved_log(self):
        found = list(self.dist.glob('installer-log-*.txt'))
        self.assertEqual(len(found), 1, found)
        self.assertRegex(found[0].name, r'^installer-log-\d{8}-\d{6}\.txt$')
        return found[0].read_text('utf-8')

    def test_14a_the_log_of_a_running_installer_beside_the_script(self):
        """--log needs no fastboot and no image, leaves the page of the tablet alone, and the tablet's serial number out."""
        run, port = self.tablet(log='==== touch screen\nTOUCH state: T3\n触摸 of TestDev1\nEND I5-5 0\n')
        self.image.unlink()
        result = self.run_sh('--log', '-s', 'TESTDEV1', '--usb-port', port, include_fastboot=False, env_override={'PIANO_USB_WAIT_SECONDS': '5'})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.saved_log(), '==== touch screen\nTOUCH state: T3\n触摸 of <SERIAL>\nEND I5-5 0\n')
        self.assertIn(str(next(self.dist.glob('installer-log-*.txt'))), result.stdout)
        self.assertFalse((run / 'installer-host').exists())
        self.assertFalse((run / 'piano/host-cache-done').exists())

    def test_14b_the_log_of_an_installer_from_before_installer_log(self):
        """v1.3.7 and older: the parts that its environment has, filtered there; its page shows the computer and gets back."""
        run, port = self.tablet(old=True)
        (run / 'piano/touch.log').write_text('THP stream failed or was removed\npiano TESTDEV1 at 192.0.2.4\n')
        (run / 'piano/setup.log').write_text('touch /dev/input/event4\n')
        result = self.run_sh('--log', '--usb-port', port, env_override={'PIANO_USB_WAIT_SECONDS': '5', 'PIANO_REMOTE_RUN_DIR': str(run)})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        text = self.saved_log()
        for part in ('==== touch.log\nTHP stream failed or was removed\npiano <SERIAL> at <IP>\n', '==== setup.log\ntouch /dev/input/event4\n'):
            self.assertIn(part, text)
        self.assertNotIn('TESTDEV1', text)
        until = time.monotonic() + 5
        while not (run / 'piano/host-cache-done').exists() and time.monotonic() < until:
            time.sleep(0.05)
        self.assertTrue((run / 'piano/host-cache-done').exists())
        self.assertFalse((run / 'installer-host').exists())

    def test_14c_a_second_start_with_the_installer_on_the_screen_brings_its_log(self):
        """What a user does who was told to run the script again: nothing in fastboot mode, and the installer is there."""
        self.set_state({'devices': []})
        _, port = self.tablet(log='TOUCH state: T4\n')
        result = self.run_sh('--usb-port', port, '--no-prefetch', env_override={'PIANO_USB_WAIT_SECONDS': '5'})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.saved_log(), 'TOUCH state: T4\n')
        self.assertIn('was left alone', result.stdout)
        self.assertNotIn('boot', [word for call in self.read_log() for word in call])

    def test_14d_no_tablet_and_no_log(self):
        result = self.run_sh('--log')
        self.assertEqual(result.returncode, 1)
        self.assertIn('No log: no tablet with the installer', result.stderr)
        self.set_state({'devices': []})
        result = self.run_sh('--no-prefetch')
        self.assertEqual(result.returncode, 1)
        self.assertIn('No tablet in fastboot mode', result.stderr)
        self.assertEqual(list(self.dist.glob('installer-log-*')), [])

    def test_14e_the_log_after_a_start_without_a_cache(self):
        run, port = self.tablet(log='TOUCH state: ok\n')
        result = self.run_sh('--usb-port', port, '--no-prefetch', env_override={'PIANO_USB_WAIT_SECONDS': '5'})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.saved_log(), 'TOUCH state: ok\n')
        self.assertFalse((run / 'installer-host').exists())
        # Nothing there, or asked not to: the start has succeeded all the same.
        for arguments in (('--no-prefetch',), ('--no-prefetch', '--no-usb-cache', '--usb-port', port)):
            result = self.run_sh(*arguments)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.saved_log()

    def powershell(self):
        """install.cmd's ::PS: lines as it runs them: session(job, port). Only the port is this computer's, and has no modem lines."""
        if not PWSH:
            self.skipTest('no PowerShell on this computer (pwsh, or its path in PIANO_PWSH)')
        text = '\n'.join(line[6:] for line in INSTALL_CMD.read_text('utf-8').splitlines() if line.startswith('::PS: '))
        command = re.search(r"(?s)\$LogCommand = @'\n(.*?)\n'@", text)[1]
        for what, to in (('$port.DtrEnable = $true\n', ''), ('$port.RtsEnable = $true\n', ''),
                         ('$comPort = $null\n', '$comPort = $null\nfunction Find-PianoComPort($Serial, $Explicit) { return $Explicit }\n'),
                         ('df -Pk /run ', f'df -Pk {self.root} '), (command, 'LOG COMMAND')):
            self.assertEqual(text.count(what), 1, what)
            text = text.replace(what, to)
        # The log's own line stays as it is: tablet() puts its paths in.
        text = text.replace('/run/', f'{self.root}/remote_run/').replace('LOG COMMAND', command)
        script = self.root / 'session.ps1'
        script.write_text(text, encoding='utf-8-sig')
        return lambda job, port: subprocess.run([PWSH, '-NoProfile', '-File', script], capture_output=True, text=True, timeout=60, env=dict(
            os.environ, PIANO_HOST_JOB=job, PIANO_HOST_WAIT='3', PIANO_HOST_LOG_DIR=str(self.dist), PIANO_HOST_IMAGE=str(self.image),
            PIANO_HOST_CACHE=str(self.dist / 'cache'), PIANO_HOST_SERIAL='TESTDEV1', PIANO_HOST_PORT=port, POWERSHELL_TELEMETRY_OPTOUT='1'))

    def test_14g_install_cmds_half_gets_the_log_and_gives_the_cache(self):
        session = self.powershell()
        (self.dist / 'cache').mkdir()
        (self.dist / 'cache/piano-prebuilt-kernel.tar.zst').write_bytes(b'kernel' * 300000)
        run, port = self.tablet(log='TOUCH state: T3\n触摸 of TestDev1\n')
        result = session('log', port)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.saved_log().lstrip('\ufeff').splitlines(), ['TOUCH state: T3', '触摸 of <SERIAL>'])
        self.assertFalse((run / 'installer-host').exists())
        next(self.dist.glob('installer-log-*.txt')).unlink()
        result = session('push', port)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual((run / 'piano/cache/piano-prebuilt-kernel.tar.zst').read_bytes(), b'kernel' * 300000)
        self.assertEqual((run / 'piano/cache/installer.img').read_bytes(), self.image_bytes)
        self.assertIn('T3', self.saved_log())
        self.assertFalse((run / 'installer-host').exists())

    def test_14h_install_cmds_half_and_an_installer_from_before_installer_log(self):
        session = self.powershell()
        run, port = self.tablet(old=True)
        (run / 'piano/touch.log').write_text('THP stream failed or was removed\n触摸 TESTDEV1 at 192.0.2.4\n')
        result = session('log', port)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('THP stream failed or was removed\n触摸 <SERIAL> at <IP>\n', self.saved_log())
        until = time.monotonic() + 5
        while not (run / 'piano/host-cache-done').exists() and time.monotonic() < until:
            time.sleep(0.05)
        self.assertTrue((run / 'piano/host-cache-done').exists())
        self.assertFalse((run / 'installer-host').exists())

    def test_14f_both_scripts_ask_for_the_same_log(self):
        line = re.search(r"LOG_COMMAND = r\'\'\'(.*)\'\'\'", INSTALL_SH.read_text())[1]
        self.assertNotIn('\n', line)
        self.assertTrue(line.isascii())
        self.assertIn("\n::PS: $LogCommand = @'\n::PS: " + line + "\n::PS: '@\n", INSTALL_CMD.read_bytes().decode().replace('\r\n', '\n'))

    def test_16_every_refusal_of_a_tablet_or_a_file_is_in_english_too(self):
        """The line after what was found says it in English, with what was (not) written and one next step."""
        written = re.compile(r'(Nothing was written to the tablet|No system partition was written)[:.] \w')
        after_options = INSTALL_SH.read_text().split('\nprint_banner\n')[1]
        for name, text, start, other in (('install.sh', after_options, r'die "|\[错误\]', '--prefetch|预下载'),
                                         ('install.cmd', INSTALL_CMD.read_text(), r'echo \[错误\]', '--prefetch|预下载|选项 |未知参数')):
            lines = text.splitlines()
            refusals = [i for i, line in enumerate(lines) if re.search(start, line) and not re.search(other, line)]
            self.assertEqual(len(refusals), 18, name)
            self.assertEqual([lines[i] for i in refusals if not written.search(lines[i + 1])], [], name)

    def cmd_block(self, prefix):
        lines = INSTALL_CMD.read_bytes().decode('utf-8').splitlines()
        return '\n'.join(line[6:] for line in lines if re.match(f'::{prefix}: ', line))

    def test_17_install_cmd_fetches_the_uefi_modules_before_the_tablet_is_looked_for(self):
        text = INSTALL_CMD.read_bytes().decode('utf-8').replace('\r\n', '\n')
        full_run = text[text.index('\n:step1\n'):text.index('\n:step3\n')]
        self.assertIn('call :check_installer_image\nif not "%EXIT_CODE%"=="0" goto :cleanup\n'
                      'call :run_uefi_prefetch\nif not "%EXIT_CODE%"=="0" goto :cleanup\ncall :run_apple_prefetch\n', full_run)
        self.assertLess(text.index('\n:step3\n'), text.index('" devices >'))
        self.assertLess(text.index('\n:step3\n'), text.index(' boot "%IMAGE%"'))
        only = text[text.index('goto :step1\n'):text.index('\n:step1\n')]
        self.assertLess(only.index('call :run_uefi_prefetch'), only.index('call :find_python3'))
        self.assertIn('if not "%UEFI_STATE%"=="all" set "EXIT_CODE=1"', only)

        step = text[text.index('\n:run_uefi_prefetch\n'):text.index('\n:run_apple_prefetch\n')]
        self.assertIn('if "%NO_PREFETCH%"=="1" goto :eof\n', step)
        self.assertIn(r'if not exist "%CACHE_DIR%\prebuilt-manifest.json" goto :eof', step)
        self.assertIn("-match '^::P[FX]: '", step)
        # What the PowerShell part answers with is what the batch part reads.
        script = self.cmd_block('PF')
        self.assertIn('$ExitGoOn, $ExitQuit, $ExitAgain, $ExitNoList = 10, 11, 12, 13', script)
        for code, then in (('10', 'goto :eof'), ('11', '('), ('12', 'goto :uefi_prefetch_try'), ('13', 'goto :eof')):
            self.assertIn(f'if "%UEFI_RC%"=="{code}" {then}\n', step)
        self.assertIn('--no-prefetch ', text[text.index('\n:show_help\n'):text.index('\n:args_done\n')])

    def test_18_install_cmd_uefi_routes_and_file_checks(self):
        script = self.cmd_block('P[FX]')
        order = ['https://ghfast.top', 'https://gh-proxy.com', 'https://ghproxy.net',
                 'https://fastly.jsdelivr.net', 'https://gcore.jsdelivr.net', 'https://cdn.jsdelivr.net']
        self.assertEqual(re.findall(r"'(https://[a-z.-]+)'", script), order)
        # jsDelivr only for a full commit: a branch or tag there can be an older copy.
        pinned = re.compile(re.search(r"-cmatch '(\^https://raw[^']+)'", script)[1])
        raw = 'https://raw.githubusercontent.com/owner/repo'
        self.assertEqual(pinned.match(f'{raw}/{"0a" * 20}/uefi/A.efi').groups(), ('owner/repo', '0a' * 20, 'uefi/A.efi'))
        for other in (f'{raw}/main/A.efi', f'{raw}/{"0a" * 19}/A.efi', f'{raw}/{"0A" * 20}/A.efi', f'{raw}/{"0a" * 20}/A.efi?x=1',
                      f'https://github.com/owner/repo/{"0a" * 20}/A.efi'):
            self.assertIsNone(pinned.match(other), other)
        self.assertIn('/gh/$($Matches[1])@$($Matches[2])/$($Matches[3])', script)
        for needed in ('SecurityProtocolType]::Tls12', '$Workers = 8', '$FirstByteMs = 8000', 'GetSystemWebProxy()', '$env:HTTPS_PROXY',
                       '[Console]::IsInputRedirected', "notmatch '^[0-9a-f]{64}$'"):
            self.assertIn(needed, script)
        # The hash is compared before anything is written, and the name is given last.
        steps = ['.ComputeHash($data)', 'WriteAllBytes("$final.part", $data)', 'Move("$final.part", $final)', '$Arrived.Enqueue(']
        self.assertEqual(sorted(steps, key=script.index), steps)
        # Nothing for tests or of the machine it runs on is in the shipped script.
        self.assertEqual(set(re.findall(r'\$env:(\w+)', script)), {'PIANO_HOST_CACHE', 'HTTPS_PROXY', 'HTTP_PROXY'})

    def test_19_install_cmd_batch_lines_have_no_unescaped_operators_in_texts(self):
        text = INSTALL_CMD.read_bytes().decode('utf-8')
        echoes = [line.strip() for line in text.splitlines() if re.match(r'\s*echo ', line)]
        self.assertGreater(len(echoes), 100)
        for line in echoes:
            bare = re.sub(r'"[^"]*"', '', re.sub(r'\^.', '', line))
            self.assertNotRegex(bare, r'[<>|&]', line)
            self.assertNotRegex(re.sub(r'%(?:[A-Z_0-9]+|~?\d)%?', '', bare), '%', line)
        self.assertNotIn('enabledelayedexpansion', text.lower())

    def apple_step(self, rows, server, proxies=(), cache=None):
        """install.sh's own program for Apple's pieces, with SERVER(url, first, last) -> (status, content range, blocks) as the network."""
        text = INSTALL_SH.read_text()
        step = text[text.index('\nprepare_apple_pieces() {'):text.index('\nrun_usb_session() {')]
        program = step[step.index("<<'PY'"):].split('\n', 1)[1].split('\nPY\n')[0]
        cache = cache or self.root / 'cache-apple'
        cache.mkdir(exist_ok=True)
        (cache / 'prebuilt-manifest.json').write_text(json.dumps(dict(remote_apple=rows) if rows is not None else {}))
        asked = []

        class Answer:
            def __init__(self, status, where, blocks):
                self.status, self.headers, self.blocks = status, {'Content-Range': where}, list(blocks)

            def read1(self, _size):
                block = self.blocks.pop(0) if self.blocks else b''
                if isinstance(block, Exception):
                    raise block
                return block

            __enter__ = lambda answer: answer
            __exit__ = lambda *a: False

        def build_opener(*handlers):
            def open_(request, timeout):
                first, last = map(int, request.get_header('Range').removeprefix('bytes=').split('-'))
                asked.append((request.full_url, first, last))
                return Answer(*server(request.full_url, first, last))
            return mock.Mock(open=open_)

        printed = io.StringIO()
        found = [(family, socket.SOCK_STREAM, 6, '', (str(n), 443)) for family in (socket.AF_INET6, socket.AF_INET) for n in range(4)]
        with mock.patch('socket.getaddrinfo', lambda *a, **k: list(found)), mock.patch.dict(os.environ, PIANO_HOST_CACHE=str(cache)), contextlib.redirect_stdout(printed), \
                mock.patch('urllib.request.build_opener', build_opener), mock.patch('urllib.request.getproxies', lambda: dict(proxies)):
            try:
                exec(compile(program, 'install.sh', 'exec'), {'__name__': '__main__'})
                code = 0
            except SystemExit as end:
                code = end.code
            self.assertEqual(socket.getaddrinfo('updates.cdn-apple.com', 443), [found[0], found[4]])   # not 8 times the wait
        return code, asked, printed.getvalue(), cache

    def apple_rows(self):
        ipsw, rows = bytearray(os.urandom(500)), []
        for name, data in (('kernelcache.x', os.urandom(300_000)), ('1-2.dmg.aea.trustcache', b'trust' * 200)):
            engine = zlib.compressobj(9, zlib.DEFLATED, -15)
            raw = engine.compress(data) + engine.flush()
            rows.append(dict(url='https://updates.cdn-apple.com/a/b.ipsw', offset=len(ipsw), bytes=len(raw), sha256=sha256_bytes(raw),
                             path=f'apple/26C1/{name}.deflate', file_bytes=len(data), file_sha256=sha256_bytes(data), _file=data))
            ipsw += raw + os.urandom(50)
        return bytes(ipsw), rows

    def test_20_install_sh_fetches_apples_pieces_from_apple_alone(self):
        ipsw, rows = self.apple_rows()
        sent = [{k: v for k, v in row.items() if k != '_file'} for row in rows]

        def server(url, first, last):
            return 206, f'bytes {first}-{last}/{len(ipsw)}', [ipsw[first:last + 1]]

        code, asked, printed, cache = self.apple_step(sent, server)
        self.assertEqual((code, asked), (0, [(r['url'], r['offset'], r['offset'] + r['bytes'] - 1) for r in rows]))
        for row in rows:
            self.assertEqual(sha256_bytes((cache / row['path']).read_bytes()), row['sha256'])
        self.assertEqual({p.suffix for p in cache.rglob('*') if p.is_file()}, {'.deflate', '.json'})
        # All there: no request. The whole file in place of its piece counts too.
        never = mock.Mock(side_effect=AssertionError('no network'))
        self.assertEqual(self.apple_step(sent, never)[:2], (0, []))
        piece = cache / rows[0]['path']
        piece.unlink()
        piece.with_suffix('').write_bytes(rows[0]['_file'])
        self.assertEqual(self.apple_step(sent, never)[:2], (0, []))
        piece.with_suffix('').unlink()
        # An older manifest has no list: nothing is said and nothing fetched.
        self.assertEqual(self.apple_step(None, never)[:3], (0, [], ''))
        # A lost connection goes on where it stopped; a damaged piece is fetched again.
        cut = iter(([ipsw[rows[0]['offset']:][:1000], ConnectionResetError()],))
        code, asked, _, _ = self.apple_step(sent, lambda url, first, last: (206, f'bytes {first}-{last}/9', next(cut, None) or [ipsw[first:last + 1]]))
        self.assertEqual((code, [first - rows[0]['offset'] for _, first, _ in asked]), (0, [0, 1000]))
        piece.write_bytes(b'?' * rows[0]['bytes'])
        self.assertEqual((self.apple_step(sent, server)[0], sha256_bytes(piece.read_bytes())), (0, rows[0]['sha256']))

    def test_21_install_sh_goes_on_without_apples_pieces(self):
        ipsw, rows = self.apple_rows()
        sent = [{k: v for k, v in row.items() if k != '_file'} for row in rows]

        def down(url, first, last):
            raise OSError('unreachable')

        for proxies, times in (((), 2), ({'https': 'http://127.0.0.1:1'}, 4)):
            code, asked, _, cache = self.apple_step(sent, down, proxies)
            self.assertEqual((code, len(asked)), (3, times))
        # A login page, other bytes of the right length and a whole file instead of a range are not taken, and not asked for without end.
        for server, times in ((lambda url, first, last: (200, None, [b'<html>']), 2),
                              (lambda url, first, last: (206, f'bytes {first}-{last}/9', [b'?' * (last - first + 1)]), 2),
                              (lambda url, first, last: (206, f'bytes 0-{last - first}/9', [ipsw[first:last + 1]]), 2)):
            code, asked, _, cache = self.apple_step(sent, server)
            self.assertEqual((code, len(asked)), (3, times))
            self.assertEqual([p.name for p in cache.rglob('*') if p.is_file()], ['prebuilt-manifest.json'])
        # Never another host than Apple's, nor a place outside the cache's own folder.
        never = mock.Mock(side_effect=AssertionError('no network'))
        for change in (dict(url='http://updates.cdn-apple.com/a'), dict(url='https://ghfast.top/https://updates.cdn-apple.com/a'),
                       dict(url='https://notapple.com/a'), dict(path='apple/26C1/../../x.deflate'), dict(path='/apple/26C1/x.deflate'),
                       dict(path='uefi/x.deflate')):
            self.assertEqual(self.apple_step([{**sent[0], **change}], never)[:2], (3, []), change)
        # The whole script then says one line and starts the tablet all the same; --no-prefetch leaves the step out.
        cache = self.dist / 'cache'
        cache.mkdir()
        (cache / 'prebuilt-manifest.json').write_text(json.dumps(dict(remote_apple=[{**sent[0], 'url': 'https://nothing.invalid/'}])))
        for args, said in (((), 1), (('--no-prefetch',), 0)):
            res = self.run_sh('--no-usb-cache', *args)
            self.assertEqual((res.returncode, res.stdout.count('The tablet fetches these 31 MiB from Apple itself over Wi-Fi.')), (0, said))
            self.assertEqual(self.read_log()[-1][-2], 'boot')

    def test_22_install_cmd_fetches_apples_pieces_by_the_same_rules(self):
        text = INSTALL_CMD.read_bytes().decode('utf-8').replace('\r\n', '\n')
        step = text[text.index('\n:run_apple_prefetch\n'):text.index('\n:run_host_prefetch\n')]
        for needed in ('if "%NO_PREFETCH%"=="1" goto :eof\n', "-match '^::P[AX]: '", 'if "%APPLE_RC%"=="0" goto :eof\n', '31 MiB'):
            self.assertIn(needed, step)
        self.assertNotIn('EXIT_CODE', step)   # it never stops an installation
        self.assertEqual(text.count('\ncall :run_apple_prefetch\n'), 2)
        script = self.cmd_block('P[AX]')
        for needed in ('$req.AllowAutoRedirect = $false', '$req.AddRange($first, $last)', '-ne 206', 'SecurityProtocolType]::Tls12'):
            self.assertIn(needed, script)
        self.assertNotIn('ReadLine', script)
        self.assertNotRegex(script, r'(?i)ghfast|gh-?proxy|jsdelivr|mirror')
        url, path = (re.compile(found) for found in re.findall(r"-cnotmatch '(\^[^']+)'", script))
        for good in ('https://updates.cdn-apple.com/2026/x.ipsw', 'https://swcdn.apple.com/x'):
            self.assertRegex(good, url)
        for bad in ('http://updates.cdn-apple.com/x', 'https://ghfast.top/https://updates.cdn-apple.com/x', 'https://notapple.com/x',
                    'https://apple.com.cn/x', 'https://a.apple.com' + '@b.cn/x'):
            self.assertNotRegex(bad, url)
        self.assertRegex('apple/26C91/141-78703-092.dmg.aea.trustcache.deflate', path)
        for bad in ('apple/26C91/../x.deflate', '../apple/26C91/x.deflate', 'apple/26C91/a/b.deflate', 'apple/26C91/x'):
            self.assertNotRegex(bad, path)

    def test_23_the_manifest_names_what_an_update_takes_from_apple(self):
        pieces = load_module('apple_pieces_test', 'tooling/build/support/apple_pieces.py')
        rows = pieces.rows()
        pins = json.loads(pieces.PINS.read_text())
        members = {m['component']: m for m in pins['members']}
        self.assertEqual([row['file_sha256'] for row in rows], [members[c]['sha256'] for c in pieces.COMPONENTS])
        self.assertTrue(all(row['url'] == pins['ipsw']['url'] and row['path'].startswith(f'apple/{pins["ipsw"]["build"]}/') for row in rows))
        # The names are the tablet's.
        sys.path.insert(0, str(REPO / 'tooling/installer'))
        self.addCleanup(sys.path.remove, str(REPO / 'tooling/installer'))
        import assembly
        import transfer
        self.assertEqual((pieces.COMPONENTS, pieces.SUFFIX), (('KernelCache', *assembly.TRUST_CACHES), transfer.RAW))
        # A macOS the record was not made for stops the build.
        other = self.root / 'pins.json'
        for change in (lambda p: p['ipsw'].update(build='26D1'), lambda p: p['ipsw'].update(server_sha256='0' * 64),
                       lambda p: p['members'][0].update(sha256='0' * 64)):
            changed = json.loads(json.dumps(pins))
            change(changed)
            other.write_text(json.dumps(changed))
            with self.assertRaisesRegex(ValueError, 'apple_pieces.py --update'):
                pieces.rows(other)
        with self.assertRaisesRegex(ValueError, 'apple_pieces.py --update'):
            pieces.rows(record=self.root / 'none.json')


if __name__ == '__main__':
    unittest.main()
