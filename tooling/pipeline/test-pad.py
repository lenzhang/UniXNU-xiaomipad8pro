#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""pad-smoke, pad-gate, pad-judge and pad-rollback against one simulated tablet. Its tools only answer known questions and never run
what they are sent, so nothing here can reach a device or change this Mac."""
import base64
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
GATE = ('storage', 'wifi-P0-state', 'wifi-P1-known-positive', 'wifi-P6-download', 'th-i-limits')


def simulate(name, args):
    path = Path(os.environ['PAD_STATE'])
    s = json.loads(path.read_text())
    fault = s['fault']

    def leave(code=0):
        path.write_text(json.dumps(s))
        sys.exit(code)

    def event(text):
        s['events'].append(text)

    def boot(kernel, ram):
        s.update(kernel=kernel, ram=ram, fastboot=False, session=s['session'] + 1, desktop=False)
        event(f"boot {kernel}{' ram' if ram else ''}")

    if name == 'fastboot':
        if args[2] == 'devices':
            print(f'{args[1]}\tfastboot' if s['fastboot'] else '')
        elif args[2] == 'reboot' and s['fastboot'] and fault != 'stuck':
            boot(s['disk'], False)
        elif args[2] == 'boot':
            boot('OTHER' if fault == 'wrong-kernel' else 'NEW', True)
        leave()
    if name == 'console':
        if 'reset fastboot' in args and fault != 'no-bootloader':
            event('to fastboot')
            s['fastboot'] = True
        leave()
    if name == 'login':
        event(f'login {args[2]}')
        s['desktop'] = not (fault == 'no-desktop' and s['kernel'] == 'NEW')
        leave()
    if name == 'chain':
        event(f'chain {args[0]}')
        s['disk'] = 'OLD' if fault != 'chain' else s['disk']
        leave(fault == 'chain')
    if name == 'r94.sh':
        assert os.environ['SESSION_PID'] == '77'
        for row in args[3:]:
            event(row)
            names = {'wifi:P0,P6': GATE[1:4], 'sleep': ['sleep-R5-all-back'], 'wifi:SCHK': ['wifi-P5-after-sleep']}.get(row, GATE if ',' in row else [row])
            for one in names:
                print(f"ROW {'FAIL' if one == fault else 'PASS'} {one}: simulated")
        s['desktop'] = True
        leave()
    if name == 'sleepnet.sh':
        event(f'timed wake {args[1]}')
        print('NET-ON' if fault != 'no-net' else 'no answer')
        leave()
    if name == 'pssh' and s['fastboot']:
        leave(255)
    if name != 'pssh':
        leave()
    command = args[1]
    coded = re.search(r'echo (\S+) \| /usr/bin/base64 -D', command)
    if coded:
        sys.stdin.read()
        command = base64.b64decode(coded[1]).decode()
    on = s['desktop']
    if 'echo "kernel $(sysctl' in command:
        print(f"kernel {s['kernel']} {int(s['ram'])}\ncpus {7 if fault == 'cpu' else 8} of 8\nstage {s['stage']}\nws-after 3\nws-reports 0\n"
              f"panics {int(fault == 'panic')}\nreports 40\nws-text {int(fault != 'no-lsof')}\nplugins NativeAdrenoMetal6.bundle/Contents/MacOS/ \n"
              "gpu-lines 9\nrefused 0\nfaults 0\nrecoveries 0")
    elif 'grep -c piano-reset-after=' in command:
        if not (fault == 'silent' and s['ram']):
            print(s['kernel'], int(s['ram']), *([7 if fault == 'cpu' else 8] if 'activecpu' in command else []))
    elif command == 'sysctl -n kern.uuid':
        print(s['kernel'])
    elif command == 'sysctl -n kern.bootsessionuuid':
        print(s['session'])
    elif command == 'sysctl -n hw.activecpu':
        print(7 if fault == 'cpu' else 8)
    elif command.startswith('stat -f %u /dev/console'):
        print(f"{501 if on else 0}\n{int(on)}\n{int(on)}")
    elif 'piano_audio_amps' in command:
        print(f"usable {'0x0' if fault == 'sound' else '0xf'} lost 0x0 starts {s['starts']} failed 0 tries")
    elif 'afplay' in command:
        s['starts'] += 0 if fault == 'sound' else 5
        print('PLAYED')
    elif 'piano_dpu_idle_state' in command:
        print('display=off' if fault == 'display' else 'display=on')
    elif command == 'shasum -a 256 /private/var/piano/userland/SHA256SUMS':
        print(f"{s['stage']}  SHA256SUMS")
    elif 'mktemp -d' in command:
        print('/private/tmp/piano-ul-s36p92.Ab12Cd34')
    elif command.startswith('tar -xpf - -C'):
        sys.stdin.buffer.read()
        event('spool')
    elif 'revert-userland-kit.sh' in command:
        event('userland')
        s['stage'] = 'a' * 64
    elif '/sbin/shutdown -r now' in command:
        boot(s['disk'], False)
    elif 'DiagnosticReports' in command:
        print(int(fault == 'panic'))
    elif not re.match(r'/bin/sync|pmset displaysleepnow|sysctl -n machdep.piano_last_console_tail', command):
        event(f'UNKNOWN {command[:80]}')
    leave()


class Pad(unittest.TestCase):
    def run_pad(self, script, *args, fault='', **state):
        """(exit status, events, rows by name, output)"""
        with tempfile.TemporaryDirectory(prefix='pad-') as tmp:
            top = Path(tmp)
            (top / 'rows').mkdir()
            for tool in ('pssh', 'fastboot', 'console', 'login', 'upgate', 'rows/r94.sh', 'rows/sleepnet.sh', 'chain'):
                (top / tool).write_text(f'exec {sys.executable} -B {HERE}/test-pad.py --as {Path(tool).name} "$@"\n' if tool.endswith('.sh') or tool == 'chain'
                                        else f'#!/bin/bash\nexec {sys.executable} -B {HERE}/test-pad.py --as {tool} "$@"\n')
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
    if sys.argv[1:2] == ['--as']:
        simulate(sys.argv[2], sys.argv[3:])
    else:
        unittest.main()
