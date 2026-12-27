# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_tablet.py (Protocol).
# Changed: on tablet_files.py's tablet; Shared among the parts and the data.
"""The installer's main process, from the interface's actions to the storage: every message checked against the format the interface
reads."""
import json
from unittest import mock

from tablet_files import Case, Fastboot, Release, Shell, tablet
import account_recipe
from layout import LAYOUT_SYSTEMS, LEAST_GIB, shares
import setup_server as setup

SAMPLES = tablet.REPO / 'tooling/installer/ui/samples.jsonl'
NONE = type(None)


def collapse(items):
    return [item for at, item in enumerate(items) if not at or items[at - 1] != item]


class Protocol(Case):
    SCREENS = {
        'welcome': {'device': dict, 'version': (str, NONE), 'macos': (str, NONE), 'installed': (dict, NONE), 'modes': list,
                    'change': (dict, NONE), 'update_check': (dict, NONE)},
        'layouts': {'disk_gb': int, 'options': list, 'selected': str, 'region': str, 'regions': list},
        'account': {'error': (str, NONE)},
        'wifi': {'networks': list, 'connecting': (str, NONE), 'error': (str, NONE), 'download_gib': (int, float)},
        'confirm': {'mode': str, 'erase': list, 'keep': list, 'sizes': list, 'minutes': int, 'reserved': list,
                    'change': (dict, NONE), 'target_version': (str, NONE)},
        'progress': {'mode': str, 'percent': int, 'eta_s': (int, NONE), 'steps': list},
        'done': {'mode': str, 'reboot_in': int, 'reserved': list, 'unmarked': bool},
        'error': {'step': str, 'detail': str, 'log': (str, NONE)},
    }
    DEVICE = {'model': str, 'ram_gb': int, 'disk_gb': int, 'battery': (int, NONE), 'charging': bool, 'systems': list}
    DATA = {'android_data', 'android_system', 'macos_data', 'linux_data', 'shared_data', 'all'}
    STEPS = {'check', 'partition', 'download', 'assemble', 'boot'}
    MODES = {'update', 'reinstall-macos', 'install', 'restore-android', 'update-installer'}

    def check(self, line):
        self.assertNotIn('\n', line)
        message = json.loads(line)
        screen = message['screen']
        self.assertEqual(set(message), {'screen', *self.SCREENS[screen]}, line)
        for key, kind in self.SCREENS[screen].items():
            self.assertIsInstance(message[key], kind, f'{screen}.{key}')
        self.assertIn(message.get('mode', 'install'), self.MODES)
        if message.get('change'):
            self.assertEqual({key: type(value) for key, value in message['change'].items()},
                             {'from': type(message['change']['from']), 'to': str, 'gib': int})
        if screen == 'welcome':
            self.assertEqual(set(message['device']), set(self.DEVICE))
            for key, kind in self.DEVICE.items():
                self.assertIsInstance(message['device'][key], kind, key)
            self.assertLessEqual(set(message['modes']), self.MODES)
            if message['update_check']:
                self.assertEqual(set(message['update_check']), {'state', 'version', 'detail'})
                self.assertIn(message['update_check']['state'], {'checking', 'up_to_date', 'error'})
        elif screen == 'layouts':
            for option in message['options']:
                self.assertEqual({name for name, *_ in option['parts']}, {*LAYOUT_SYSTEMS[option['id']], 'shared'})
                self.assertEqual(option['parts'][-1][0], 'macos')   # the interface gives it the rest
                self.assertTrue(all(least is None or LEAST_GIB[name] == least <= gib for name, gib, least in option['parts']))
            self.assertEqual(message['regions'], list(account_recipe.REGIONS))
        elif screen == 'wifi':
            self.assertIn(message['error'], {'auth', 'dhcp', 'dns', 'proxy', 'timeout', None})
            for network in message['networks']:
                self.assertEqual(set(network), {'ssid', 'signal', 'secure'})
        elif screen in ('confirm', 'done'):
            self.assertLessEqual(set(message.get('erase', [])) | set(message.get('keep', [])), self.DATA)
            self.assertLessEqual(set(message['reserved']), {'linux'})
        elif screen == 'progress':
            self.assertTrue(0 <= message['percent'] <= 100)
            for step in message['steps']:
                self.assertIn(step['id'], self.STEPS)
                self.assertIn(step['state'], {'pending', 'active', 'done'})
                self.assertIn(set(step) - {'id', 'state'}, (set(), {'done_bytes', 'total_bytes', 'rate_bps'}))
        elif screen == 'error':
            self.assertIn(message['step'], self.STEPS)
        return message

    def server(self, t, net='true', release=None, **options):
        """(the server on tablet T, what it sends). Every installer it makes uses the fakes of tablet_files.py."""
        release = release or Release(t)
        t.reset()
        shell = Shell(t)
        patcher = mock.patch.object(tablet.macos_release, 'release', lambda: release.macos)
        patcher.start()
        self.addCleanup(patcher.stop)
        runs = iter(range(1000))
        self.made += 1
        place = self.folder / f'server{self.made}'
        place.mkdir()

        def make(mode, **kwargs):
            return tablet.TabletInstaller(mode, work=place / f'work{next(runs)}', **kwargs)
        sent = []
        options.setdefault('reboot', lambda action: None)
        options.setdefault('mark', lambda: None)
        server = setup.Server(sent.append, installer=make, net=str(net), release=dict(version=release.version, macos=release.macos),
                              installer_options=dict(shell=shell, fastboot=Fastboot(shell, tablet.CFG['disk']),
                                                     assembly=release.module()), **options)
        server.start()
        return server, sent

    def act(self, server, *actions):
        for action in actions:
            server.handle(action)
            if server.worker:
                server.worker.join()

    def test_the_interface_samples_have_this_format(self):
        for line in SAMPLES.read_text().splitlines():
            self.check(line)

    def test_a_fresh_installation_message_by_message(self):
        t = self.tablet()
        net = self.folder / 'piano-net'
        net.write_text('#!/bin/sh\ncase "$1" in\nscan) echo \'{"ssid":"home","signal":3,"secure":true}\';;\n'
                       'status) echo \'{"state":"DISCONNECTED","ssid":"","ip":""}\';;\n'
                       'connect) [ "$3" = right ] || { echo auth; exit 1; };;\nesac\n')
        net.chmod(0o755)
        reboots, marks = [], []
        release = Release(t)
        server, sent = self.server(t, net, release, reboot=reboots.append, mark=lambda: marks.append(1))
        secret = 'quoted"\\value'   # privacy-scan: ok (made up)
        actions = [dict(action='lang', value='en'), dict(action='mode', value='install'),
                   dict(action='layout', id='android-linux-macos', region='ja_JP', sizes=dict(android=100, linux=40, shared=8)),
                   dict(action='account', user='Bad', password=secret, confirm=secret),
                   dict(action='account', user='local_1', password=secret, confirm='wrong'),
                   dict(action='account', user='local_1', password=secret, confirm=secret), dict(action='wifi_scan'),
                   dict(action='wifi_connect', ssid='home', psk='wrong'), dict(action='wifi_connect', ssid='home', psk='right'),
                   dict(action='back'), dict(action='wifi_connect', ssid='home', psk='right'), dict(action='confirm')]
        self.act(server, *actions, dict(action='reboot'), dict(action='reboot'))
        messages = [self.check(line) for line in sent]
        self.assertEqual(collapse([m['screen'] for m in messages]),
                         ['welcome', 'layouts', 'account', 'wifi', 'confirm', 'wifi', 'confirm', 'progress', 'done'])
        self.assertEqual(messages[0]['modes'], ['install'])
        self.assertIn('auth', [m['error'] for m in messages if m['screen'] == 'wifi'])
        self.assertEqual([m['error'] for m in messages if m['screen'] == 'account'], [None, 'user', 'password'])
        self.assertEqual([m['reserved'] for m in messages if m['screen'] in ('confirm', 'done')], [['linux']] * 3)
        self.assertEqual([m['sizes'][1:] for m in messages if m['screen'] == 'confirm'],
                         [[['shared', 8], ['linux', 40], ['android', 100]]] * 2)
        table = server.installer.table
        self.assertEqual({key: gib for key, gib in shares(table, 'android-linux-macos').items() if key != 'macos'},
                         dict(android=100, linux=40, shared=8))
        progress = [m for m in messages if m['screen'] == 'progress']
        self.assertEqual([s['id'] for s in progress[0]['steps']], ['check', 'partition', 'download', 'assemble', 'boot'])
        self.assertEqual(progress[-1]['percent'], 100)
        self.assertTrue(all(a['percent'] <= b['percent'] for a, b in zip(progress, progress[1:])))
        self.assertEqual(reboots, ['reboot'])   # the countdown and the button
        self.assertGreater(len(marks), len(actions))
        # The account and region reach the assembly's file and nothing else.
        self.assertIn('local_1', release.recipes[-1])
        self.assertIn('ja_JP', release.recipes[-1])
        esp = t.files()
        log = esp[tablet.LOG].decode()
        self.assertIn('STEP boot', log)
        self.assertNotIn('quoted', ''.join(sent) + ''.join(data.decode('latin-1') for data in esp.values()))
        self.assertFalse(list(self.folder.rglob('recipe.toml')))
        # Installed again, the same layout starts from the sizes the tablet has.
        again, _ = self.server(t)
        self.act(again, dict(action='mode', value='install'))
        self.assertEqual({o['id']: o['parts'][0][:2] for o in again.current()['options'] if 'android' in o['id']},
                         {'android-macos': ['android', 64], 'android-linux-macos': ['android', 100]})

    def test_what_is_erased_and_kept_is_said_before_it_starts(self):
        t = self.installed('android-linux-macos')
        server, sent = self.server(t)
        server.online = lambda: True
        self.assertEqual(self.check(sent[-1])['modes'], ['update', 'reinstall-macos', 'install', 'restore-android'])
        account = dict(action='default_account')
        said = {}
        for mode, more in (('install', [dict(action='layout', id='macos'), account]), ('update', []), ('restore-android', []),
                           ('reinstall-macos', [dict(action='layout', id='android-linux-macos'), account])):
            self.act(server, dict(action='mode', value=mode), *more)
            message = self.check(sent[-1])
            said[mode] = sorted(message['erase']), sorted(message['keep'])
        self.assertEqual(said, {
            'install': (['android_data', 'linux_data', 'macos_data', 'shared_data'], []),
            'update': ([], ['android_data', 'android_system', 'linux_data', 'macos_data', 'shared_data']),
            'restore-android': (['all'], ['android_system']),
            'reinstall-macos': (['macos_data'], ['android_data', 'android_system', 'linux_data', 'shared_data'])})

    def test_the_account_is_asked_only_for_a_new_data_volume(self):
        server = setup.Server(lambda line: None, mark=lambda: None)
        server.probe = mock.Mock()
        server.layouts, server.confirm = lambda: dict(screen='layouts'), lambda: dict(screen='confirm')
        server.online = lambda: True
        self.act(server, dict(action='mode', value='reinstall-macos'), dict(action='layout', id='macos'))
        self.assertEqual(server.current()['screen'], 'account')
        for name in ('root', 'www', 'calendar'):
            self.act(server, dict(action='account', user=name, password='a', confirm='a'))
            self.assertEqual(server.current()['error'], 'reserved')
        self.act(server, dict(action='account', user='local', password='', confirm=''))
        self.assertEqual(server.current()['error'], 'password')
        self.act(server, dict(action='account', user='local', password='first', confirm='first'))
        self.assertEqual(server.current()['screen'], 'confirm')
        self.act(server, dict(action='back'))
        self.assertEqual(server.current(), dict(screen='account', error=None))
        self.act(server, dict(action='default_account'))
        self.assertFalse(server.account)
        for mode in ('update', 'restore-android'):
            self.act(server, dict(action='mode', value=mode))
            self.assertEqual(server.current()['screen'], 'confirm')

    def test_a_fault_outside_the_transaction_shows_the_error_screen(self):
        sent = []
        server = setup.Server(sent.append, net='/nonexistent/piano-net', mark=lambda: None)
        server.probe = mock.Mock(new_macos=lambda: None)
        self.act(server, dict(action='mode', value='update'))
        error = self.check(sent[-1])
        self.assertEqual((error['screen'], error['step']), ('error', 'check'))
        self.assertIn('piano-net', error['detail'])

    def test_an_error_shows_the_step_and_retry_carries_on(self):
        t = self.tablet()
        release = Release(t)
        assemble, failures = release.assemble, [RuntimeError('HTTP 404 for https://example.invalid/part')]

        def flaky(*args, **kwargs):
            if failures:
                kwargs['release'].progress('download', 1, 2)
                raise failures.pop()
            return assemble(*args, **kwargs)
        release.assemble = flaky
        server, sent = self.server(t, release=release)
        server.online = lambda: True
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos', region='en_GB'),
                 dict(action='default_account'), dict(action='confirm'))
        error = self.check(sent[-1])
        self.assertEqual((error['screen'], error['step'], error['log']), ('error', 'download', tablet.LOG))
        self.assertIn('HTTP 404', error['detail'])
        self.assertIn('HTTP 404', t.files()[tablet.LOG].decode())
        # Started again, the installer says it is unfinished and offers what that installation was given.
        again, shown = self.server(t, release=release)
        self.assertEqual(self.check(shown[-1])['installed'], dict(version=None, layout='macos', finished=False))
        self.act(again, dict(action='mode', value='install'))
        self.assertEqual([json.loads(shown[-1])[key] for key in ('screen', 'selected', 'region')], ['layouts', 'macos', 'en_GB'])
        # A computer that drives the tablet over USB keeps this side from writing.
        self.act(server, dict(action='back'))
        self.assertEqual(self.check(sent[-1])['screen'], 'confirm')
        driven = server.probe.path(setup.HOST)
        driven.touch()
        before = list(t.log)
        self.act(server, dict(action='confirm'))
        self.assertEqual((self.check(sent[-1])['screen'], t.log), ('error', before))
        self.assertIn('over USB', json.loads(sent[-1])['detail'])
        driven.unlink()
        self.act(server, dict(action='back'), dict(action='confirm'))
        self.assertEqual(self.check(sent[-1]), dict(screen='done', mode='install', reboot_in=setup.REBOOT_SECONDS, reserved=[], unmarked=False))
        # The retry carried on: the table and the ESP were not made twice.
        self.assertEqual([entry[0] for entry in t.log if entry[0] in ('table', 'mkfs.fat')], ['table', 'mkfs.fat'])

    def test_a_low_battery_stops_before_anything_is_written(self):
        t = self.tablet()
        server, sent = self.server(t)
        server.online = lambda: True
        t.power(20, False)
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos'), dict(action='default_account'))
        t.changes = 0
        self.act(server, dict(action='confirm'))
        self.assertEqual((self.check(sent[-1])['screen'], json.loads(sent[-1])['step'], t.changes), ('error', 'check', 0))


if __name__ == '__main__':
    import unittest
    unittest.main()
