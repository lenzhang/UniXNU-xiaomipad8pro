#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""pad-smoke, pad-gate and pad-judge against a simulated tablet (simulated-tablet.py)."""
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
    def run_pad(self, script, *args, fault='', state_out=None, **state):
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
            kit.mkdir()
            (kit / 'inst-x').mkdir()
            (kit / 'manifest.json').write_text(json.dumps({'installed_predecessor': {'kernel': {'uuid': 'OLD'}, 'stage_sums_sha256': 'a' * 64}}))
            state = {'fault': fault, 'kernel': 'OLD', 'disk': 'OLD', 'ram': False, 'fastboot': False, 'session': 1, 'desktop': True,
                     'stage': 'b' * 64, 'starts': 3, 'events': [], **state}
            (top / 'state.json').write_text(json.dumps(state))
            env = {**os.environ, 'PAD_STATE': str(top / 'state.json'), 'PIPE_SIM': '1', 'PIPE_SERIAL': 'abcd1234', 'PIPE_LOCK_PID': '77', 'PIPE_PSSH': str(top / 'pssh'),
                   'PIPE_FASTBOOT': str(top / 'fastboot'), 'PIPE_CONSOLE': str(top / 'console'), 'PIPE_HIDLOGIN': str(top / 'login'),
                   'PIPE_UPGATE': str(top / 'upgate'), 'PIPE_SECRET': str(top / 'secret'), 'PIPE_ROWS': str(top / 'rows'), 'PIPE_ROW_BASE': str(top),
                   'PIPE_CHAIN': str(top / 'chain'), 'PIPE_DESKTOP': str(state.get('desk', 1)), 'PIPE_TRIAL': str(state.get('trial', 0))}
            done = subprocess.run(['bash', HERE / f'pad-{script}.sh', 'pad1', *(str(kit) if a == 'KIT' else a for a in args), str(top / 'out')],
                                  env=env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
            rows = top / 'out/rows.txt'
            found = {m[2]: m[1] for m in re.finditer(r'(?m)^ROW (\w+) ([^:]+):', rows.read_text())} if rows.is_file() else {}
            events = json.loads((top / 'state.json').read_text())['events']
            final = json.loads((top / 'state.json').read_text())
            if state_out is not None:
                state_out.append(final)
            events = final['events']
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


class SshOptions(Pad):
    """Every ssh call the tablet scripts make carries bounded client timeouts and keepalives."""
    EXPECTED = ['-o', 'ConnectTimeout=8', '-o', 'ServerAliveInterval=4', '-o', 'ServerAliveCountMax=3']

    def test_gate_and_judge_ssh_calls_are_bounded(self):
        runs = (lambda seen: self.run_pad('gate', 'NEW', 'b' * 64, 'NativeAdrenoMetal6.bundle', kernel='NEW', state_out=seen),
                lambda seen: self.run_pad('judge', 'NEW', kernel='NEW', state_out=seen))
        for run in runs:
            seen = []
            run(seen)
            calls = seen[0].get('pssh_options', [])
            self.assertTrue(calls, 'the script called ssh')
            for options in calls:
                self.assertEqual(options, self.EXPECTED)


class After(Pad):
    def test_judge(self):
        cases = ((0, {}), (0, {'desktop': False}), (2, {'kernel': 'OLD'}), (1, {'fastboot': True}), (1, {'fault': 'cpu'}), (1, {'fault': 'panic'}),
                 (1, {'fault': 'no-desktop', 'desktop': False}))
        for (want, state), result in self.each(lambda case: self.run_pad('judge', 'NEW', **{'kernel': 'NEW', **case[1]}), cases):
            with self.subTest(state):
                self.assertEqual(result[0], want)



class Trial(Pad):
    """PIPE_TRIAL=1: the 90 s RAM trial rows are boot, cpus and desktop only; the image resets itself to ABL."""
    def trial(self, **more):
        return self.run_pad('smoke', 'image', 'NEW', 'OLD', trial=1, ram_resets=1, **more)

    def test_green(self):
        code, events, rows, out = self.trial()
        self.assertEqual(code, 0, out)
        self.assertEqual(events, ['to fastboot', 'boot NEW ram', 'login smoke', 'boot OLD', 'login back'])
        self.assertEqual(set(rows), {'boot', 'cpus', 'desktop'})
        self.assertEqual(set(rows.values()), {'PASS'})

    def test_rows_are_desktop_and_8_cpus_only(self):
        for fault, row in (('cpu', 'cpus'), ('no-desktop', 'desktop')):
            code, _, rows, out = self.trial(fault=fault)
            with self.subTest(fault):
                self.assertEqual((code, rows[row]), (1, 'FAIL'), out)
                self.assertEqual(set(rows), {'boot', 'cpus', 'desktop'})

    def test_no_desktop_when_abi_changes(self):
        code, _, rows, out = self.trial(desk=0)
        self.assertEqual((code, rows['desktop']), (0, 'INFO'), out)


class DirectInstall(unittest.TestCase):
    """pad-install.sh when the tablet sits in ABL fastboot: matching serial installs through the chain's maint-session.py,
    unreachable ssh with a different fastboot serial is refused before any write."""
    UUID = '11111111-2222-3333-4444-555555555555'

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='pad-install-')
        self.addCleanup(self.tmp.cleanup)
        self.top = Path(self.tmp.name)
        for d in ('home/bin', 'bin', 'kit/scripts', 'kit/inst-s36p92', 'kit/ul-s36p92/live/staging/userland',
                  'kit/metal/NativeAdrenoMetal6.bundle/Contents/MacOS', 'out'):
            (self.top / d).mkdir(parents=True)
        (self.top / 'home/bin/dwarfdump').write_text(f"#!/bin/sh\necho 'UUID: {self.UUID} (arm64) /x'\n")
        (self.top / 'home/bin/dwarfdump').chmod(0o755)
        (self.top / 'secret').write_text('x')
        for name in ('KC-s36p92.bin', 'K-s36p92.macho', 'K-s36p92.macho.trustcache'):
            (self.top / 'kit' / name).write_text(name)
        (self.top / 'kit/manifest.json').write_text(json.dumps({'installed_predecessor': {'stage_sums_sha256': 'a' * 64}}))
        (self.top / 'kit/scripts/plugin-name.py').write_text("print('NativeAdrenoMetal6.bundle')\n")
        self.plugin = self.top / 'kit/metal/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal'
        self.plugin.write_text('new plugin\n')
        import hashlib
        self.plugin_sha = hashlib.sha256(self.plugin.read_bytes()).hexdigest()
        (self.top / 'kit/ul-s36p92/live/staging/userland/SHA256SUMS').write_text('c' * 64 + '  x\n')
        subprocess.run(['tar', '-cf', str(self.top / 'kit/ul-s36p92/live/userland-update.tar'), '-C',
                        str(self.top / 'kit/ul-s36p92/live/staging'), 'userland/SHA256SUMS'], check=True)
        fastboot_py = """import os, sys
args = sys.argv[1:]
open(os.path.join(os.environ['STUB_TOP'], 'fastboot.log'), 'a').write(' '.join(args) + '\\n')
ser = None
if args and args[0] == '-s':
    ser, args = args[1], args[2:]
if args and args[0] == 'devices':
    for d in filter(None, os.environ.get('FAKE_FB_DEVICES', '').split(',')):
        if ser is None or d.lower() == ser.lower():
            print(d + '\\tfastboot')
sys.exit(0)
"""
        (self.top / 'bin/fastboot').write_text('#!' + sys.executable + '\n' + fastboot_py)
        pssh_py = r"""import base64, json, os, re, sys
top = os.environ['STUB_TOP']
st_path = os.path.join(top, 'state.json')
st = json.load(open(st_path))
args = sys.argv[1:]
opts, rest, i = [], [], 0
while i < len(args):
    if args[i] == '-o' and i + 1 < len(args):
        opts += args[i:i + 2]
        i += 2
    elif args[i].startswith('-') and not rest:
        opts.append(args[i])
        i += 1
    else:
        rest.append(args[i])
        i += 1
mode = 'disk' if st['mode'] == 'disk' else 'abl'
cmd = ' '.join(rest[1:])
open(os.path.join(top, 'pssh-' + mode + '.log'), 'a').write(cmd + '\n')
open(os.path.join(top, 'pssh-options-' + mode + '.log'), 'a').write(json.dumps(opts) + '\n')
if st['mode'] != 'disk':
    sys.exit(255)
m = re.search(r'echo (\S+) \| /usr/bin/base64 -D', cmd)
if m:
    sys.stdin.read()
    cmd = base64.b64decode(m.group(1)).decode()
if 'shutdown -r now' in cmd:
    st['session'] = 's3' if st['session'] == 's2' else 's2'
    json.dump(st, open(st_path, 'w'))
elif '/usr/sbin/lsof' in cmd:
    print('/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal')
elif 'apply-update.sh' in cmd:
    print('apply-update.sh: startup handoff complete (live: ok; files and stage both  x; see /state)')
elif 'PianoMicNS' in cmd:
    pass
elif 'test "$(sysctl -n kern.uuid)"' in cmd and 'bootsessionuuid' in cmd:
    print(st['session'])
elif 'echo $(( $(date +%s)' in cmd:
    print(200)
elif 'pgrep -x WindowServer' in cmd:
    print(1234)
elif cmd.startswith('shasum -a 256 /private/var/ngpu'):
    print(os.environ['KIT_NA_SHA'] + '  ' + cmd.split()[-1])
elif cmd.startswith('umask 077; mktemp -d /private/tmp/piano-ul-s36p92'):
    print('/private/tmp/piano-ul-s36p92.Ab12Cd34')
elif cmd.startswith('tar -xpf - -C'):
    sys.stdin.buffer.read()
elif cmd.startswith('test "$(stat -f %u /dev/console)"'):
    pass
elif cmd.startswith('nohup /usr/bin/caffeinate') or cmd.startswith('test ! -e /Library'):
    pass
elif cmd == 'echo ok':
    print('ok')
sys.exit(0)
"""
        (self.top / 'bin/pssh').write_text('#!' + sys.executable + '\n' + pssh_py)
        (self.top / 'bin/upgate').write_text('#!/bin/sh\necho "$@" >> "$STUB_TOP/upgate.log"\n')
        (self.top / 'bin/console').write_text('#!/bin/sh\necho "$@" >> "$STUB_TOP/console.log"\n')
        (self.top / 'bin/hidlogin').write_text('#!/bin/sh\necho "$@" >> "$STUB_TOP/hidlogin.log"\n')
        (self.top / 'maint-session.py').write_text("import sys\nprint('maint-session ' + ' '.join(sys.argv[1:]))\n")
        chain = """#!/bin/bash
echo "$*" >> "$STUB_TOP/chain.log"
if [[ $1 == install ]]; then
    python3 "$STUB_TOP/maint-session.py" --serial "$PIPE_SERIAL" install >> "$STUB_TOP/chain.log"
    python3 -c "import json, os; p=os.path.join(os.environ['STUB_TOP'], 'state.json'); s=json.load(open(p)); s['mode']='disk'; json.dump(s, open(p, 'w'))"
fi
if [[ $1 == verify ]]; then
    echo "== verify pad1 TAG t boot deadbeef"
    echo "-- cold reboot"
fi
exit 0
"""
        (self.top / 'bin/chain').write_text(chain)
        for name in ('fastboot', 'pssh', 'upgate', 'console', 'hidlogin', 'chain'):
            (self.top / 'bin' / name).chmod(0o755)
        (self.top / 'state.json').write_text(json.dumps({'mode': 'abl', 'session': 's1'}))

    def run_install(self, devices):
        env = {**os.environ, 'HOME': str(self.top / 'home'), 'STUB_TOP': str(self.top),
               'FAKE_FB_DEVICES': devices, 'KIT_NA_SHA': self.plugin_sha,
               'PIPE_SERIAL': 'abcd1234', 'PIPE_LOCK_PID': '77', 'PIPE_SIM': '0',
               'PIPE_PSSH': str(self.top / 'bin/pssh'), 'PIPE_FASTBOOT': str(self.top / 'bin/fastboot'),
               'PIPE_CONSOLE': str(self.top / 'bin/console'), 'PIPE_HIDLOGIN': str(self.top / 'bin/hidlogin'),
               'PIPE_UPGATE': str(self.top / 'bin/upgate'), 'PIPE_SECRET': str(self.top / 'secret'),
               'PIPE_ROWS': str(self.top), 'PIPE_ROW_BASE': str(self.top), 'PIPE_CHAIN': str(self.top / 'bin/chain')}
        done = subprocess.run(['bash', HERE / 'pad-install.sh', 'pad1', str(self.top / 'kit'), str(self.top / 'out')],
                              env=env, cwd=self.top, capture_output=True, text=True, stdin=subprocess.DEVNULL)
        def log(name):
            p = self.top / name
            return p.read_text() if p.is_file() else ''
        return done.returncode, done.stdout + done.stderr, log

    def test_matching_fastboot_serial_skips_ssh_park_and_installs_via_maint_session(self):
        code, out, log = self.run_install('abcd1234')
        self.assertEqual(code, 0, out)
        self.assertIn('DISK INSTALL + VERIFY PASS', out)
        self.assertIn('maint-session --serial abcd1234 install', log('chain.log'))
        self.assertEqual(log('upgate.log'), '', 'no pre-park ssh gate')
        self.assertNotIn('reset fastboot', log('console.log'), 'no console reset into fastboot')
        self.assertEqual(log('pssh-abl.log').splitlines(), ['echo ok'], 'ssh was probed only to see it unreachable')
        self.assertNotIn('pre-install', out)
        fb = log('fastboot.log').splitlines()
        self.assertFalse(any(w in line.split() for line in fb for w in ('flash', 'erase', 'set_active')), fb)

    def test_ssh_options_are_bounded(self):
        code, out, log = self.run_install('abcd1234')
        self.assertEqual(code, 0, out)
        expected = ['-o', 'ConnectTimeout=8', '-o', 'ServerAliveInterval=4', '-o', 'ServerAliveCountMax=3']
        seen = []
        for mode in ('abl', 'disk'):
            seen += [json.loads(line) for line in log(f'pssh-options-{mode}.log').splitlines()]
        self.assertTrue(seen, 'the installer called ssh')
        for options in seen:
            self.assertEqual(options, expected)

    def test_ssh_unreachable_mismatched_fastboot_serial_is_refused_before_any_write(self):
        for devices in ('deadbeef', 'aaaa1111,bbbb2222'):
            with self.subTest(devices=devices):
                for name in ('chain.log', 'fastboot.log', 'console.log', 'upgate.log', 'pssh-abl.log'):
                    (self.top / name).unlink(missing_ok=True)
                (self.top / 'state.json').write_text(json.dumps({'mode': 'abl', 'session': 's1'}))
                code, out, log = self.run_install(devices)
                self.assertEqual(code, 2, out)
                self.assertIn('fastboot shows', out)
                self.assertEqual(log('chain.log'), '', 'nothing was installed')
                self.assertFalse(any(w in log('fastboot.log') for w in ('flash', 'erase', 'set_active')))

if __name__ == '__main__':
    unittest.main()
