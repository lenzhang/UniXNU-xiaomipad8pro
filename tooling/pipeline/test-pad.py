#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""pad-smoke, pad-gate, pad-judge and pad-rollback against a simulated tablet (simulated-tablet.py)."""
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent


class Pad(unittest.TestCase):
    def run_pad(self, script, *args, fault='', **state):
        """(exit status, events, rows by name, output)"""
        with tempfile.TemporaryDirectory(prefix='pad-') as tmp:
            top = Path(tmp)
            (top / 'rows').mkdir()
            for tool in ('pssh', 'fastboot', 'console', 'login', 'upgate', 'rows/r94.sh', 'rows/sleepnet.sh', 'chain'):
                (top / tool).write_text(f'exec {sys.executable} -ISB {HERE}/simulated-tablet.py {Path(tool).name} "$@"\n' if tool.endswith('.sh') or tool == 'chain'
                                        else f'#!/bin/bash\nexec {sys.executable} -ISB {HERE}/simulated-tablet.py {tool} "$@"\n')
                (top / tool).chmod(0o755)
            (top / 'rows/wjudge.py').write_text('')
            (top / 'rows/shell94.py').write_text("print('ROW PASS usb-D1: simulated')\n")
            (top / 'rows.out').write_text('ROW INFO usb-shell-base: 20 answers, ms median 0.3 max\n')
            (top / 'secret').write_text('x')
            kit = top / 'kit'
            (kit / 'inst-x/pad-side').mkdir(parents=True)
            (kit / 'inst-x/rollback-userland/pad1').mkdir(parents=True)
            for name in ('pad-side/revert-userland-kit.sh', *(f'rollback-userland/pad1/{n}' for n in ('apply-update.sh', 'install-rollback.sh', 'userland-update.tar'))):
                (kit / 'inst-x' / name).write_text(name)
            (kit / 'manifest.json').write_text(json.dumps({'installed_predecessor': {'kernel': {'uuid': 'OLD'}, 'stage_sums_sha256': 'a' * 64}}))
            state = {'fault': fault, 'kernel': 'OLD', 'disk': 'OLD', 'ram': False, 'fastboot': False, 'session': 1, 'desktop': True,
                     'stage': 'b' * 64, 'starts': 3, 'events': [], **state}
            (top / 'state.json').write_text(json.dumps(state))
            env = {**os.environ, 'PAD_STATE': str(top / 'state.json'), 'PIPE_SIM': '1', 'PIPE_SERIAL': 'abcd1234', 'PIPE_LOCK_PID': '77', 'PIPE_PSSH': str(top / 'pssh'),
                   'PIPE_FASTBOOT': str(top / 'fastboot'), 'PIPE_CONSOLE': str(top / 'console'), 'PIPE_HIDLOGIN': str(top / 'login'),
                   'PIPE_UPGATE': str(top / 'upgate'), 'PIPE_SECRET': str(top / 'secret'), 'PIPE_ROWS': str(top / 'rows'), 'PIPE_ROW_BASE': str(top),
                   'PIPE_CHAIN': str(top / 'chain'), 'PIPE_DESKTOP': str(state.get('desk', 1))}
            done = subprocess.run(['bash', HERE / f'pad-{script}.sh', 'pad1', *(str(kit) if a == 'KIT' else a for a in args), str(top / 'out')],
                                  env=env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
            rows = top / 'out/rows.txt'
            found = {m[2]: m[1] for m in re.finditer(r'(?m)^ROW (\w+) ([^:]+):', rows.read_text())} if rows.is_file() else {}
            events = json.loads((top / 'state.json').read_text())['events']
            self.assertEqual([e for e in events if e.startswith('UNKNOWN')], [], done.stderr)
            return done.returncode, events, found, done.stdout + done.stderr


    def each(self, run, cases):
        """(case, run(case)) of independent simulated tablets, four at a time."""
        with ThreadPoolExecutor(4) as pool:
            return list(zip(cases, pool.map(run, cases)))


class Smoke(Pad):
    def smoke(self, **more):
        return self.run_pad('smoke', 'image', 'NEW', 'OLD', **more)

    def test_green(self):
        code, events, rows, out = self.smoke()
        self.assertEqual(code, 0, out)
        self.assertEqual(events, ['to fastboot', 'boot NEW ram', 'login smoke', 'wifi:P0,P6', 'login display', 'timed wake start', 'sleep', 'timed wake stop',
                                  'to fastboot', 'boot OLD', 'login back'])
        self.assertEqual(set(rows.values()), {'PASS'})
        self.assertLessEqual({'boot', 'cpus', 'sound', 'display', 'wifi-P6-download', 'sleep-R5-all-back', 'same-boot'}, set(rows))

    def test_each_red_row_ends_on_the_installed_system(self):
        cases = (('cpu', 'cpus'), ('sound', 'sound'), ('display', 'display'), ('wifi-P6-download', 'wifi-P6-download'),
                 ('sleep-R5-all-back', 'sleep-R5-all-back'), ('no-net', 'sleep'), ('wrong-kernel', 'boot'), ('no-desktop', 'desktop'))
        for (fault, row), (code, events, rows, out) in self.each(lambda case: self.smoke(fault=case[0]), cases):
            with self.subTest(fault):
                self.assertEqual((code, rows[row], events[-2:]), (1, 'FAIL', ['boot OLD', 'login back']), out)

    def test_not_back(self):
        code, _, _, out = self.smoke(fault='stuck')
        self.assertEqual(code, 9, out)

    def test_another_installed_kernel_is_not_touched(self):
        self.assertEqual(self.smoke(kernel='THIRD')[:2], (1, []))

    def test_a_pair_without_a_desktop(self):
        code, events, rows, out = self.smoke(desk=0)
        self.assertEqual((code, rows['display'], rows['sleep']), (0, 'INFO', 'INFO'), out)
        self.assertNotIn('sleep', events)


class Gate(Pad):
    def gate(self, **more):
        return self.run_pad('gate', 'NEW', 'b' * 64, 'NativeAdrenoMetal6.bundle', **{'kernel': 'NEW', **more})

    def test_green(self):
        code, _, rows, out = self.gate()
        self.assertEqual(code, 0, out)
        self.assertIn('GATE PASS: ', out)
        self.assertEqual(set(rows.values()), {'PASS'})

    def test_red_rows_are_named(self):
        cases = (('cpu', 'cpus'), ('panic', 'panic'), ('no-lsof', 'bundle'), ('storage', 'storage'), ('no-net', 'usb-net-wake'))
        for (fault, row), (code, _, _, out) in self.each(lambda case: self.gate(fault=case[0]), cases):
            with self.subTest(fault):
                self.assertEqual(code, 1, out)
                self.assertRegex(out, rf'GATE RED: .*\b{row}\b')
        self.assertRegex(self.gate(ram=True)[3], r'GATE RED: .*failed: kernel')
        self.assertRegex(self.gate(stage='c' * 64)[3], r'GATE RED: .*failed: stage')


class After(Pad):
    def test_judge(self):
        cases = ((0, {}), (0, {'desktop': False}), (2, {'kernel': 'OLD'}), (1, {'fastboot': True}), (1, {'fault': 'cpu'}), (1, {'fault': 'panic'}),
                 (1, {'fault': 'no-desktop', 'desktop': False}))
        for (want, state), result in self.each(lambda case: self.run_pad('judge', 'NEW', **{'kernel': 'NEW', **case[1]}), cases):
            with self.subTest(state):
                self.assertEqual(result[0], want)

    def test_rollback(self):
        new = {'kernel': 'NEW', 'disk': 'NEW'}
        code, events, _, out = self.run_pad('rollback', 'KIT', **new)
        self.assertEqual(code, 0, out)
        self.assertEqual(events, ['to fastboot', 'chain rollback', 'boot OLD', 'spool', 'userland', 'boot OLD', 'login rollback'])
        code, events, _, _ = self.run_pad('rollback', 'KIT', **new, stage='a' * 64)
        self.assertEqual((code, events), (0, ['to fastboot', 'chain rollback', 'boot OLD', 'login rollback']), 'the same userland is left')
        for fault, (code, _, _, out) in self.each(lambda fault: self.run_pad('rollback', 'KIT', fault=fault, **new), ('chain', 'stuck', 'no-bootloader')):
            with self.subTest(fault):
                self.assertEqual(code, 1)
                self.assertIn('ROLLBACK RED', out)


if __name__ == '__main__':
    unittest.main()
