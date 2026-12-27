#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos tests/image/test_project_links.py
# 041e13e343ff6f7f0d35d805c07a1eae7eb6d418 (AirPlay call assertion)
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
"""Offline host tests for the AirPlay 4:2:0 system task and defaults merge."""

import importlib.util
import plistlib
import shlex
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
spec = importlib.util.spec_from_file_location('test_stage', HERE / 'test-stage.py')
ts = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ts)
stage = ts.stage

UNIT = 'piano-airplay-420'
LABEL = f'com.unixnu.{UNIT}'
SCRIPT = HERE / f'{UNIT}.sh'
SCRIPT_DEST = f'/usr/local/libexec/{UNIT}'
DOMAIN = '/Library/Preferences/com.apple.airplay'
FILES = {
    SCRIPT_DEST: (SCRIPT, '0755', 'file', '-'),
}
SENDER = 'senderSupports4k60444'
BOOLEANS = {
    'receiverSupports444': False,
    'AVConfBasedMirroringReceiverAllowAllDevices': False,
    'AVConfBasedMirroringSenderAllowAllDevices': False,
}
DEFAULTS = {**BOOLEANS, SENDER: 0}

# A file-backed defaults for the startup test. No host preference domains are opened.
PREFS_TOOL = r'''import plistlib
import sys
from pathlib import Path

prefs = Path('airplay.plist')
verb, domain, key, *args = sys.argv[1:]
with open('calls', 'a') as log:
    print('defaults', *sys.argv[1:], file=log)
values = plistlib.loads(prefs.read_bytes()) if prefs.exists() else {}
if verb == 'read':
    if key not in values:
        sys.exit(1)
    value = values[key]
    print(int(value) if isinstance(value, bool) else value)
elif verb == 'write':
    if key == 'senderSupports4k60444' and Path('deny').exists():
        sys.exit(1)
    values[key] = {('-int', '0'): 0, ('-bool', 'false'): False}[tuple(args)]
    prefs.write_bytes(plistlib.dumps(values))
'''


def airplay_plan():
    plan = stage.load_manifest(ROOT / 'configs/userland.toml')
    return dict(plan, units=[u for u in plan['units'] if u['name'] == UNIT])


class AirPlay420Tests(unittest.TestCase):
    def test_it_is_a_once_per_boot_task_of_the_helper(self):
        rows = (HERE / 'startup-jobs/tasks.h').read_text().split('{ .scope')
        [row] = [row for row in rows if f'"{LABEL}"' in row]
        self.assertIn(f'"{SCRIPT_DEST}", NULL', row)
        self.assertIn('AT_LOAD | ONLY_ONCE', row)

    def test_manifest_and_plan_include_unit_default_on(self):
        [unit] = airplay_plan()['units']
        self.assertTrue(unit['on'])
        self.assertTrue(unit['default_on'])
        self.assertFalse(unit['planned'])
        self.assertCountEqual([entry['dest'] for entry in unit['files']], FILES.keys())
        for entry in unit['files']:
            source, mode, kind, _ = FILES[entry['dest']]
            self.assertEqual(entry['owner'], 'root:wheel')
            self.assertEqual(entry['mode'], mode)
            self.assertEqual(entry['kind'], kind)
            self.assertEqual(entry['build'], 'copy')
            self.assertEqual(entry['sources'], [str(source.relative_to(ROOT))])
        self.assertIsNone(stage.dest_kind(f'{DOMAIN}.plist'))

        res = subprocess.run(
            [sys.executable, '-B', str(HERE / 'stage.py'), '--plan', '--no-npu-runtime'],
            cwd=ROOT, capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn(f'{UNIT} [on]:', res.stdout)
        for dest, (source, mode, kind, _) in FILES.items():
            self.assertIn(f'  {dest}  root:wheel {mode}  {kind}  copy of {source.relative_to(ROOT)}', res.stdout)

    def test_stage_tree_carries_exact_bytes_and_no_cdhash(self):
        plan = airplay_plan()
        with tempfile.TemporaryDirectory(prefix='airplay-stage-') as tmp:
            built = stage.build_all(plan, Path(tmp) / 'build')
            tree = stage.staging_tree(plan, built)

        self.assertCountEqual([f['dest'] for f, _ in built], FILES.keys())
        expected_rows = []
        for dest, (source, mode, kind, label) in FILES.items():
            f, data = next((f, data) for f, data in built if f['dest'] == dest)
            self.assertEqual(data, source.read_bytes(), dest)
            self.assertIsNone(f['cdhash'])
            self.assertFalse(f.get('slice_cdhashes'))
            staged = f'files/{UNIT}/{Path(dest).name}'
            sha = ts.sha(data)
            self.assertEqual(tree[staged], (data, int(mode, 8)))
            expected_rows.append([UNIT, kind, '1', mode, 'root', 'wheel', sha, staged, dest, label])
            self.assertIn(f'{sha}  {staged}\n', tree['SHA256SUMS'][0].decode())
        rows = [line.split('\t') for line in tree['manifest.tsv'][0].decode().splitlines()
                if line and not line.startswith('#')]
        self.assertCountEqual(rows, expected_rows)

    @unittest.skipUnless(Path('/usr/bin/defaults').is_file(), 'requires macOS defaults')
    def test_merge_forces_false_preserves_other_keys_and_is_idempotent_with_errexit(self):
        unrelated = {'customPriorKey': {'keep': True}}
        cases = {
            'missing keys': (unrelated, [f'{key}: unset -> false' for key in BOOLEANS] + [f'{SENDER}: unset -> 0']),
            'owner values': (
                {
                    **unrelated,
                    SENDER: True,
                    'receiverSupports444': True,
                    'AVConfBasedMirroringReceiverAllowAllDevices': '',
                    'AVConfBasedMirroringSenderAllowAllDevices': 1,
                },
                [
                    'receiverSupports444: 1 -> false',
                    'AVConfBasedMirroringReceiverAllowAllDevices: unset -> false',
                    'AVConfBasedMirroringSenderAllowAllDevices: 1 -> false',
                    f'{SENDER}: 1 -> 0',
                ],
            ),
        }
        for name, (initial, expected_logs) in cases.items():
            # cfprefsd can write to /tmp even when the per-user temp directory is restricted.
            with self.subTest(case=name), tempfile.TemporaryDirectory(prefix='airplay-prefs-', dir='/tmp') as tmp:
                domain = Path(tmp).resolve() / 'com.apple.airplay'
                prefs = Path(f'{domain}.plist')
                prefs.write_bytes(plistlib.dumps(initial))
                script = SCRIPT.read_text()
                self.assertIn(f'\nD={DOMAIN}\n', script)
                script = script.replace(f'\nD={DOMAIN}\n', f'\nD={shlex.quote(str(domain))}\n')
                script = script.replace('/usr/bin/logger -t piano-airplay-420', 'echo')
                command = ['/bin/bash', '-e', '-c', script]
                first = subprocess.run(command, capture_output=True, text=True, timeout=30)
                self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
                self.assertCountEqual(first.stdout.splitlines(), expected_logs)
                merged = prefs.read_bytes()
                values = plistlib.loads(merged)
                self.assertEqual(values, {**initial, **DEFAULTS})
                self.assertIs(type(values[SENDER]), int)
                for key in BOOLEANS:
                    self.assertIs(values[key], False)

                mtime = prefs.stat().st_mtime_ns
                second = subprocess.run(command, capture_output=True, text=True, timeout=30)
                self.assertEqual(second.returncode, 0, second.stderr)
                self.assertEqual(second.stdout, '')
                self.assertEqual(second.stderr, '')
                self.assertEqual(prefs.read_bytes(), merged)
                self.assertEqual(prefs.stat().st_mtime_ns, mtime)

    @unittest.skipUnless(sys.platform == 'darwin', 'PianoHelper uses the macOS SDK')
    def test_airplay_mirrors_without_444(self):
        """Run PianoHelper's task on the staged script for boot and payload replacement."""
        keep = {'customPriorKey': {'keep': True}}
        correct = {**keep, **DEFAULTS}
        with tempfile.TemporaryDirectory(prefix='airplay-task-') as tmp:
            root = Path(tmp)
            caller = root / 'caller'
            subprocess.run(['xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2',
                            HERE / 'test-full-airplay-1227.c', '-o', caller], check=True, timeout=60)
            plan = airplay_plan()
            tree = stage.staging_tree(plan, stage.build_all(plan, root / 'build'))
            data, mode = tree[f'files/{UNIT}/{UNIT}']
            tool = ts.write(root / 'prefs.py', PREFS_TOOL)
            defaults = shlex.join([sys.executable, '-B', str(tool)])
            script = data.decode().replace('/usr/bin/defaults', defaults).replace('/usr/bin/logger', 'echo')
            for name, initial in [('absent', {}), ('upgrade', {**correct, SENDER: True}),
                                  ('correct', correct), ('denied', keep)]:
                with self.subTest(case=name):
                    case = root / name
                    case.mkdir()
                    prefs = case / 'airplay.plist'
                    if initial:
                        ts.write(prefs, plistlib.dumps(initial))
                    if name == 'denied':
                        (case / 'deny').touch()
                    installed = case / UNIT
                    command = [caller, installed]
                    if name == 'upgrade':
                        ts.write(installed, '#!/bin/sh\nexit 1\n', mode)
                        command.append(ts.write(case / 'replacement', script, mode))
                    else:
                        ts.write(installed, script, mode)
                    result = subprocess.run(command, cwd=case, capture_output=True, text=True, check=True, timeout=30)
                    calls = (case / 'calls').read_text().splitlines()
                    self.assertIn(f'defaults read {DOMAIN} {SENDER}', calls)
                    if name == 'correct':
                        self.assertFalse(any(' write ' in call for call in calls))
                        self.assertEqual(result.stdout, '')
                    else:
                        self.assertIn('defaults write /Library/Preferences/com.apple.airplay senderSupports4k60444 -int 0', calls)
                    values = plistlib.loads(prefs.read_bytes())
                    if name == 'denied':
                        self.assertIn(f'{SENDER}: write failed', result.stdout)
                        self.assertEqual(values, {**keep, **BOOLEANS})
                        continue
                    self.assertEqual(values, {**initial, **DEFAULTS})
                    self.assertIs(type(values[SENDER]), int)
                    for key in BOOLEANS:
                        self.assertIs(values[key], False)
                    before = prefs.read_bytes(), prefs.stat().st_mtime_ns
                    (case / 'calls').write_text('')
                    again = subprocess.run([caller, installed], cwd=case, capture_output=True, text=True, check=True, timeout=30)
                    self.assertEqual((again.stdout, again.stderr), ('', ''))
                    self.assertEqual((prefs.read_bytes(), prefs.stat().st_mtime_ns), before)
                    self.assertCountEqual((case / 'calls').read_text().splitlines(),
                                          [f'defaults read {DOMAIN} {key}' for key in DEFAULTS])

                    observed = {key: int(values[key]) for key in DEFAULTS}
                    res, _ = self.observe('', prefs=observed)
                    self.assertIn(f'preference {SENDER}: 0 (not a negotiation result)', res.stdout)
                    self.assertIn('negotiated chroma: unknown', res.stdout)
                    res, _ = self.observe(
                        'PianoVideoVT encoder stream 56360001 pid 23 first picture after 211 ms: '
                        'HEVC 4:2:0 8-bit full range 1920x1080 from 420f, fps 30 bitrate 2000000 gop 9\n',
                        prefs=observed)
                    self.assertIn('chroma sent by the hardware: 4:2:0 in 1;', res.stdout)

    def observe(self, log, *args, prefs=None, log_status=0, state='encoder_direct_inputs 90 encoder_staged_inputs 3\nall hw 1\n'):
        """Run --observe with every tool it calls replaced; any call it should not make fails the test."""
        with tempfile.TemporaryDirectory(prefix='airplay-observe-') as tmp:
            tools = Path(tmp)
            (tools / 'log.txt').write_text(log)
            (tools / 'state.txt').write_text(state)
            stubs = {
                'defaults': f"""[ "$1" = read ] || {{ echo "$*" >> {shlex.quote(tmp)}/writes; exit 1; }}
case $3 in {''.join(f'{k}) echo {v} ;; ' for k, v in (prefs or {}).items())}*) exit 1 ;; esac""",
                'log': f'echo "$*" > {shlex.quote(tmp)}/log.args; cat {shlex.quote(tmp)}/log.txt; exit {log_status}',
                'sysctl': f'cat {shlex.quote(tmp)}/state.txt',
                'logger': f'echo "$*" >> {shlex.quote(tmp)}/writes',
            }
            script = SCRIPT.read_text()
            for name, body in stubs.items():
                ts.write(tools / name, f'#!/bin/sh\n{body}\n'.encode()).chmod(0o755)
                script = script.replace(f'/usr/bin/{name} ', f'{shlex.quote(str(tools / name))} ')
                script = script.replace(f'/usr/sbin/{name} ', f'{shlex.quote(str(tools / name))} ')
            res = subprocess.run(['/bin/sh', '-c', script, UNIT, '--observe', *args], capture_output=True, text=True, timeout=30)
            self.assertFalse((tools / 'writes').exists(), 'observation wrote something')
            called = (tools / 'log.args').read_text() if (tools / 'log.args').exists() else ''
            return res, called

    def test_observe_reports_the_encoder_evidence(self):
        head = '2026-12-27 10:00:00.000 Df kernel[0:123] (PianoVideo) PianoVideoVT encoder '
        res, called = self.observe(
            'Timestamp Ty Process[PID:TID]\n'
            f'{head}pid 321 refused setting ProfileLevel = HEVC_Main444_AutoLevel status -12902\n'
            f'{head}stream 00000a01 pid 321 first picture after 45 ms: HEVC 4:2:0 8-bit video range 1920x1080 from 420v, fps 60 bitrate 8000000 gop 120\n'
            f'{head}stream 00000a01 pid 321 end: accepted 18000 delivered 18000 failed 0 longest gap 120 ms pts span 299990 ms wall span 300010 ms input changes 0\n'
            f'{head}stream 00000a02 pid 321 first picture after 60 ms: HEVC 4:2:0 10-bit full range 1280x720 from xf20, fps 60 bitrate 8000000 gop 120\n',
            '7', prefs={'receiverSupports444': 0, 'senderSupports4k60444': 1})
        self.assertEqual((res.returncode, res.stderr), (0, ''))
        self.assertIn('--last 7m ', called)
        self.assertEqual(res.stdout.splitlines(), [
            'preference receiverSupports444: 0 (not a negotiation result)',
            'preference AVConfBasedMirroringReceiverAllowAllDevices: unset (not a negotiation result)',
            'preference AVConfBasedMirroringSenderAllowAllDevices: unset (not a negotiation result)',
            'preference senderSupports4k60444: 1 (not a negotiation result)',
            'encoder_direct_inputs 90 encoder_staged_inputs 3',
            'pid 321 refused setting ProfileLevel = HEVC_Main444_AutoLevel status -12902',
            'stream 00000a01 pid 321 first picture after 45 ms: HEVC 4:2:0 8-bit video range 1920x1080 from 420v, fps 60 bitrate 8000000 gop 120',
            'stream 00000a01 pid 321 end: accepted 18000 delivered 18000 failed 0 longest gap 120 ms pts span 299990 ms '
            'wall span 300010 ms input changes 0; picture times lead the wall clock by -20 ms',
            'stream 00000a02 pid 321 first picture after 60 ms: HEVC 4:2:0 10-bit full range 1280x720 from xf20, fps 60 bitrate 8000000 gop 120',
            'the sender asked the encoder for 4:4:4 and was refused: 1',
            'hardware streams: 2 (HEVC 2, ended 1)',
            'chroma sent by the hardware: 4:2:0 in 2; the negotiated one if screen sending was the only encoder client',
            'sound: not visible here',
        ])

    def test_observe_keeps_chroma_unknown_without_a_picture(self):
        for prefs in ({}, dict.fromkeys(DEFAULTS, 0)):   # preferences alone settle nothing
            res, called = self.observe('Timestamp Ty Process[PID:TID]\n', prefs=prefs, state='')
            self.assertEqual((res.returncode, res.stderr), (0, ''))
            self.assertIn('--last 10m ', called)
            self.assertIn('encoder inputs since boot: unknown', res.stdout)
            self.assertIn('negotiated chroma: unknown (the hardware encoded no picture in this time)', res.stdout)
            self.assertNotIn('4:2:0', res.stdout)
        res, _ = self.observe('', log_status=1)
        self.assertEqual(res.returncode, 1)
        self.assertIn('negotiated chroma: unknown (the kernel log cannot be read)', res.stdout)
        res, called = self.observe('', '5m')
        self.assertEqual((res.returncode, called), (64, ''))

    def test_install_sh_check_repair_and_rollback(self):
        plan = airplay_plan()
        empty_plan = stage.load_manifest(ROOT / 'configs/userland-none.toml')
        for shell in ts.SHELLS:
            with self.subTest(shell=shell), tempfile.TemporaryDirectory(prefix='airplay-install-') as tmp:
                rig = ts.Rig(Path(tmp), shell)
                staging = rig.tmp / 'stage'
                tree = stage.staging_tree(plan, stage.build_all(plan, rig.tmp / 'build'))
                empty_tree = stage.staging_tree(empty_plan, stage.build_all(empty_plan, rig.tmp / 'build-empty'))
                stage.sync_tree(staging, tree)
                original_prefs = plistlib.dumps({'receiverSupports444': True})
                prefs = ts.write(rig.root(f'{DOMAIN}.plist'), original_prefs)
                state = rig.root('/private/var/db/piano-userland')

                rc, out = rig.run('--boot')
                self.assertEqual(rc, 0, out)
                self.assertEqual(prefs.read_bytes(), original_prefs)
                for dest, (source, mode, _, _) in FILES.items():
                    installed = rig.root(dest)
                    self.assertFalse(installed.is_symlink())
                    self.assertEqual(installed.read_bytes(), source.read_bytes(), dest)
                    self.assertEqual(stat.S_IMODE(installed.stat().st_mode), int(mode, 8))
                manifest = tree['manifest.tsv'][0].decode().splitlines()[1:]
                self.assertCountEqual((state / 'receipt.tsv').read_text().splitlines(), manifest)

                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertIn('--live done: ok (changed:)', out)
                self.assertFalse(any(call.startswith(('bootstrap ', 'bootout ', 'kickstart ')) for call in rig.calls))
                rc, out = rig.run('--check')
                self.assertEqual(rc, 0, out)

                installed = rig.root(SCRIPT_DEST)
                installed.chmod(0o600)
                rc, out = rig.run('--check')
                self.assertEqual(rc, 1, out)
                installed.chmod(0o755)
                installed.write_bytes(b'#!/bin/sh\nexit 1\n')
                rc, out = rig.run('--check')
                self.assertEqual(rc, 1, out)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                self.assertEqual(installed.read_bytes(), SCRIPT.read_bytes())
                self.assertEqual(stat.S_IMODE(installed.stat().st_mode), 0o755)
                rc, out = rig.run('--check')
                self.assertEqual(rc, 0, out)

                stage.sync_tree(staging, empty_tree)
                rc, out = rig.run('--live')
                self.assertEqual(rc, 0, out)
                for dest in FILES:
                    self.assertFalse(rig.root(dest).exists())
                self.assertEqual(prefs.read_bytes(), original_prefs)


if __name__ == '__main__':
    unittest.main()
