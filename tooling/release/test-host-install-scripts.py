#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for tooling/release/host-install/{install.sh,install.cmd} and pack-maint-release.py launcher staging."""
import hashlib
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock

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
        sys.stderr.write(f'{var}: {props[var]}\\n')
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
        env['MOCK_FB_STATE'] = str(self.state_path)
        env['MOCK_FB_LOG'] = str(self.log_path)
        if include_fastboot:
            env['PATH'] = f'{self.bin_dir}:{env.get("PATH", "")}'
        else:
            # Build a minimal PATH containing standard POSIX utilities but no fastboot binary.
            clean_bin = self.root / 'no-fb-bin'
            clean_bin.mkdir(exist_ok=True)
            for tool in ('sh', 'awk', 'sed', 'tr', 'dirname', 'basename', 'shasum', 'sha256sum', 'cat', 'pwd', 'env', 'python3'):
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
        for token in ('Xiaomi Pad 8 Pro (piano)', '--serial', '--image', '--fix-slot-a', '--skip-sha256', 'ANDROID_SERIAL'):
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
            # Check balanced double quotes outside `%` expansion artifacts.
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


if __name__ == '__main__':
    unittest.main()
