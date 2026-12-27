#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""piano-icloud.sh under sh and dash on a model of launchd, the network, the clock and push. Nothing outside a temporary folder."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / 'piano-icloud.sh'
PHOTOS = ['com.apple.photolibraryd', 'com.apple.cloudphotod']
SEED = ['com.apple.bird', 'com.apple.mediastream.mstreamd', 'com.apple.findmy.findmylocateagent',
        'com.apple.findmymacmessenger', 'com.apple.icloud.findmydeviced.findmydevice-user-agent']
OTHERS = ['com.apple.accountsd', 'com.apple.akd', 'com.apple.calaccessd', 'com.apple.dataaccess.dataaccessd',
          'com.apple.cloudd', 'com.apple.FileProvider']
LOOP = 'spawn scheduled\n\truns = 9\n\tlast terminating signal = Abort trap: 6'
PRIVATE = '198.51.100.7'   # stands for every address or name a tool prints

# One program behind every stubbed name. The launchctl, sntp and scutil texts are those of macOS 27 (the listing's empty first line,
# its tabs, "Bad request."), the job fields those of `launchctl print`.
STUB = r'''
import fcntl, json, os, sys, time
name, args = os.path.basename(sys.argv[0]), sys.argv[1:]
path = os.environ['WORLD']
lock = open(path + '.lock', 'w'); fcntl.flock(lock, fcntl.LOCK_EX)
w = json.load(open(path))
def leave(code=0):
    json.dump(w, open(path + '.new', 'w')); os.replace(path + '.new', path); sys.exit(code)
def advance(seconds):
    w['time'] += seconds
    for event in [e for e in w['events'] if e[0] <= w['time']]:
        w['events'].remove(event); w[event[1]] = event[2]
if name != 'logger': w['calls'].append(' '.join([name, *args]))
if name == 'launchctl':
    verb, target = args[0], args[1]
    domain, _, label = target.rpartition('/') if target.count('/') > (not target.startswith('system')) else (target, '', '')
    if verb in w['fail'] or f'{verb} {label}' in w['fail']: leave(5)
    if verb == 'print-disabled':
        if w['listing'] is not None: print(w['listing']); leave()
        print('\n\tdisabled services = {')
        for key, value in w['table'].items(): print(f'\t\t"{key}" => {value}')
        print('\t}'); leave()
    if verb in ('enable', 'disable'): w['table'][label] = verb + 'd'; leave()
    if verb == 'bootstrap':
        label = os.path.basename(args[2])[:-len('.plist')]
        if w['table'].get(label) == 'disabled': leave(5)
        w['loaded'].append(label); leave()
    if verb == 'bootout': w['loaded'].remove(label); leave()
    if verb == 'print':
        if label not in w['loaded'] + ['com.apple.apsd']:
            print(f'Bad request.\nCould not find service "{label}" in domain for user gui: 501', file=sys.stderr); leave(113)
        print(f'{target} = {{\n\tstate = ' + w['jobs'].get(label, 'not running\n\truns = 1\n\tlast exit code = 0') +
              '\n\tendpoints = {\n\t\tstate = active\n\t}\n}'); leave()
if name == 'scutil':
    if w['network']: leave()
    if args[-1] != '0': leave(1)
    if w['hang']:
        w['waiting'] = os.getpid(); json.dump(w, open(path, 'w')); fcntl.flock(lock, fcntl.LOCK_UN); time.sleep(60)
    while not w['network'] and w['events']: advance(10)
    leave(0 if w['network'] else 1)
if name == 'sntp':
    if not w['server']: print('sntp: Exchange failed: Timeout', file=sys.stderr); leave(69)
    print(f"{w['offset']:+.6f} +/- 0.012345 time.apple.com {w['private']}"); leave()
if name == 'nettop':
    print(',state,\napsd.148,,')
    if w['push']: print(f"tcp4 {w['private']}:50123<->{w['private']}:5223,Established,")
    leave()
if name == 'sysctl': print(f"{{ sec = {1797000000 - int(w['offset'])}, usec = 0 }} Thu Jan  1 00:00:00 1970"); leave()
if name == 'date': print(1797000000 - int(w['offset']) + w['time']); leave()
if name == 'sleep': advance(int(args[0])); leave()
leave()
'''


class World:
    def __init__(self, root, shell, **state):
        self.root, self.shell = Path(root), shell
        self.world, self.home = self.root / 'world.json', self.root / 'home of a user'
        self.home.mkdir()
        (self.root / 'bin').mkdir()
        stub = self.root / 'stub.py'
        stub.write_text(STUB)
        for name in ('launchctl', 'scutil', 'sntp', 'nettop', 'sysctl', 'date', 'sleep', 'logger'):
            path = self.root / 'bin' / name
            path.symlink_to(stub)
        stub.write_text(f'#!{sys.executable} -IS\n' + STUB)
        stub.chmod(0o755)
        table = state.pop('table', {})
        self.save(dict(dict(table=table, loaded=[l for l in SEED + PHOTOS + OTHERS if table.get(l) != 'disabled'], jobs={}, fail=[],
                            listing=None, network=True, server=True, offset=0.2, push=True, hang=False, time=50, events=[], calls=[],
                            private=PRIVATE), **state))

    def save(self, state):
        self.world.write_text(json.dumps(state))

    def read(self):
        return json.loads(self.world.read_text())

    def change(self, **state):
        self.save(dict(self.read(), **state))

    def command(self, *args):
        env = dict(PATH=f"{self.root / 'bin'}:/usr/bin:/bin", HOME=str(self.home), WORLD=str(self.world))
        return dict(args=[self.shell, str(SCRIPT), *args], env=env, stdin=subprocess.DEVNULL, text=True)

    def run(self, *args):
        self.change(calls=[])
        return subprocess.run(**self.command(*args), capture_output=True, timeout=120)

    def file(self, name):
        path = self.home / 'Library/Application Support/com.unixnu.piano/icloud' / name
        return path.read_text() if path.exists() else ''

    def status(self):
        return dict(word.split('=', 1) for word in self.file('status').split())

    def changes(self):
        return [c for c in self.read()['calls'] if c.split()[:2][-1] in ('enable', 'disable', 'bootstrap', 'bootout')]

    def restart(self):
        """What launchd does: every job that is not switched off is loaded again."""
        table = self.read()['table']
        self.change(loaded=[l for l in SEED + PHOTOS + OTHERS if table.get(l) != 'disabled'], jobs={}, time=50)


def seeded(photos='disabled'):
    return dict({l: 'disabled' for l in SEED}, **{l: photos for l in PHOTOS})


class Checks:
    def worlds(self, **state):
        with tempfile.TemporaryDirectory() as root:
            yield World(root, self.shell, **state)

    def ok(self, result, code=0):
        self.assertEqual((result.returncode, result.stderr), (code, ''), result.stdout)
        self.assertNotIn(PRIVATE, result.stdout)

    def test_seed_table_is_given_back_once(self):
        # The second table is the one a tablet had on 2026-11-22: photos given back by hand, the rest still off.
        for photos, given in (('disabled', 4), ('enabled', 2)):
            for w in self.worlds(table=seeded(photos)):
                self.ok(w.run())
                state = w.read()
                for label in PHOTOS + SEED[:2]:
                    self.assertEqual(state['table'][label], 'enabled')
                    self.assertIn(label, state['loaded'])
                for label in SEED[2:]:
                    self.assertEqual(state['table'][label], 'disabled')   # Find My is not this task's
                self.assertEqual((w.status()['state'], w.status()['restored']), ('ready', str(given)))
                w.restart()
                self.ok(w.run())
                self.assertEqual(w.changes(), [])

    def test_a_fresh_account_is_left_alone(self):
        for w in self.worlds():
            self.ok(w.run())
            self.assertEqual(w.changes(), [])
            self.assertEqual((w.read()['table'], w.status()['state']), ({}, 'ready'))

    def test_user_choice_before_the_first_run(self):
        # One job switched off, on a new table and on a seed table that was given back earlier.
        for before in ({}, {l: 'enabled' for l in SEED + PHOTOS}):
            for w in self.worlds(table=dict(before, **{'com.apple.bird': 'disabled'})):
                self.ok(w.run())
                self.assertEqual(w.changes(), [])
                self.assertEqual(w.read()['table']['com.apple.bird'], 'disabled')
                self.assertEqual((w.status()['drive'], w.status()['photos']), ('com.apple.bird:disabled', 'ok'))

    def test_user_choice_after_the_restore(self):
        for w in self.worlds(table=seeded()):
            self.ok(w.run())
            w.change(table=dict(w.read()['table'], **{l: 'disabled' for l in SEED}))
            w.restart()
            self.ok(w.run())
            self.assertEqual(w.changes(), [])
            self.assertEqual(w.status()['drive'], 'com.apple.bird:disabled')

    def test_late_network_wrong_clock_late_push(self):
        # The network comes at 200 s, twelve days off; timed steps the clock at 212 s, apsd connects at 260 s.
        for w in self.worlds(table=seeded(), network=False, offset=1036800, push=False,
                             events=[[200, 'network', True], [212, 'offset', 0.1], [260, 'push', True]]):
            self.ok(w.run())
            calls = [c for c in w.read()['calls']]
            wait = calls.index('scutil -w State:/Network/Global/DNS -t 0')
            self.assertLess(calls.index('launchctl enable gui/%d/com.apple.bird' % os.getuid()), wait)   # needs no network
            self.assertFalse([c for c in calls[:wait] if c.startswith(('sntp', 'nettop'))])
            status = w.status()
            self.assertEqual([status[k] for k in ('state', 'network', 'clock', 'push')], ['ready', 'ok', 'ok', 'connected'])
            self.assertTrue(200 <= int(status['elapsed']) < 600, status)

    def not_ready(self, field, value, **state):
        for w in self.worlds(**state):
            self.ok(w.run())
            self.assertEqual(w.status()[field], value)
            self.assertEqual(w.status()['state'], 'ready' if value == 'ok' else 'incomplete')
            self.assertEqual(w.changes(), [])
            now = w.run('--status')
            self.ok(now, 0 if value == 'ok' else 1)
            self.assertIn(f'{field}={value} ', now.stdout)

    def test_push_unconnected(self):
        self.not_ready('push', 'unconnected', push=False)

    def test_clock_off(self):
        self.not_ready('clock', 'off', offset=-1036800)

    def test_no_time_server(self):
        self.not_ready('clock', 'unread', server=False)

    def test_service_respawning(self):
        self.not_ready('photos', 'com.apple.cloudphotod:respawning', jobs={'com.apple.cloudphotod': LOOP})

    def test_push_respawning(self):
        self.not_ready('push', 'respawning', jobs={'com.apple.apsd': LOOP})

    def test_first_start_is_no_fault(self):
        self.not_ready('photos', 'ok', jobs={'com.apple.cloudphotod': 'spawn scheduled\n\truns = 1\n\tlast exit code = (never exited)'})

    def test_service_not_loaded(self):
        self.not_ready('calendar', 'com.apple.calaccessd:not-loaded',
                       loaded=[l for l in SEED + PHOTOS + OTHERS if l != 'com.apple.calaccessd'])

    def test_status_changes_nothing(self):
        for w in self.worlds(table=seeded(), network=False):
            before = w.read()['table']
            self.ok(w.run('--status'), 1)
            self.assertEqual((w.changes(), w.read()['table'], list(w.home.iterdir())), ([], before, []))

    def test_unreadable_listing_decides_nothing(self):
        for state in (dict(listing=''), dict(listing='\n\tdisabled services = {\n\t\t"com.apple.bi'), dict(fail=['print-disabled'])):
            for w in self.worlds(table=seeded(), **state):
                self.ok(w.run(), 1)   # PianoHelper runs a failed task again
                self.assertEqual((w.changes(), w.file('restored.tsv')), ([], ''))
                w.change(listing=None, fail=[])
                self.ok(w.run())
                self.assertEqual(w.status()['restored'], '4')

    def test_interrupted_restore_is_finished(self):
        for w in self.worlds(table=seeded(), fail=['enable com.apple.mediastream.mstreamd']):
            self.ok(w.run(), 1)
            self.assertEqual(w.read()['table']['com.apple.bird'], 'enabled')
            w.restart()
            w.change(fail=[])
            self.ok(w.run())   # the table no longer looks like the seed's; the recorded decision does
            self.assertEqual(w.read()['table']['com.apple.mediastream.mstreamd'], 'enabled')
            self.assertEqual(w.status()['restored'], '4')

    def test_failed_load_waits_for_the_next_login(self):
        for w in self.worlds(table=seeded(), fail=['bootstrap']):
            self.ok(w.run())
            self.assertEqual(w.status()['drive'], 'com.apple.bird:not-loaded')
            w.restart()
            self.ok(w.run())
            self.assertEqual(w.status()['state'], 'ready')

    def test_rollback_and_it_stays(self):
        for w in self.worlds(table=seeded('enabled')):
            before = w.read()
            self.ok(w.run('--rollback'))
            self.assertEqual(w.changes(), [])
            self.ok(w.run())
            self.ok(w.run('--rollback'))
            after = w.read()
            self.assertEqual(after['table'], before['table'])
            self.assertEqual(sorted(after['loaded']), sorted(before['loaded']))
            w.restart()
            self.ok(w.run())
            self.assertEqual(w.changes(), [])

    def test_sign_out_and_restart(self):
        # Signing out ends the push connection only. The jobs are the system's, not the account's: nothing is changed again.
        for w in self.worlds(table=seeded()):
            self.ok(w.run())
            table = w.read()['table']
            w.change(push=False)
            w.restart()
            self.ok(w.run())
            self.assertEqual((w.changes(), w.read()['table']), ([], table))
            self.assertEqual((w.status()['state'], w.status()['push']), ('incomplete', 'unconnected'))

    def test_stop_while_waiting(self):
        for w in self.worlds(network=False, hang=True):
            child = subprocess.Popen(**w.command(), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            for _ in range(400):
                if 'waiting' in w.read():
                    break
                time.sleep(0.05)
            waiter = w.read()['waiting']
            self.assertEqual((w.status()['state'], w.status()['network']), ('incomplete', 'waiting'))
            child.send_signal(signal.SIGTERM)
            self.assertEqual(child.wait(10), 0)
            for _ in range(100):
                try:
                    os.kill(waiter, 0)
                except ProcessLookupError:
                    break
                time.sleep(0.05)
            else:
                self.fail('the wait outlived the task')
            child.communicate()

    def test_words_only(self):
        # The state folder holds launchd labels, fixed words and numbers.
        for w in self.worlds(table=seeded()):
            self.ok(w.run())
            self.assertRegex(w.file('status'), r'\Astate=ready network=ok clock=ok push=connected account=ok calendar=ok drive=ok '
                                               r'photos=ok restored=4 elapsed=\d+\n\Z')
            for line in w.file('restored.tsv').splitlines():
                self.assertRegex(line, r'\Acom\.apple\.[A-Za-z.]+\t(disabled|enabled|default)\t(restored|kept)\Z')

    def test_arguments(self):
        for w in self.worlds():
            result = w.run('--other')
            self.assertEqual((result.returncode, w.read()['calls']), (2, []))


class Sh(Checks, unittest.TestCase):
    shell = '/bin/sh'


class Dash(Checks, unittest.TestCase):
    shell = '/bin/dash'


def run_one(test):
    result = unittest.TestResult()
    test.run(result)
    return test.id(), [text for _, text in result.failures + result.errors]


if __name__ == '__main__':
    # Every case has a world of its own and mostly waits for short programs: run them side by side.
    cases = [test for kind in (Sh, Dash) for test in unittest.defaultTestLoader.loadTestsFromTestCase(kind)]
    with ThreadPoolExecutor(10) as pool:
        results = list(pool.map(run_one, cases))
    for name, faults in results:
        for fault in faults:
            print(f'FAIL {name}\n{fault}')
    failed = sum(bool(faults) for _, faults in results)
    print(f'{len(results) - failed} of {len(results)} passed')
    sys.exit(bool(failed))
