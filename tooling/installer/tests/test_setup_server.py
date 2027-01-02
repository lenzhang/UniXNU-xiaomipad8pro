# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_tablet.py (Protocol).
# Changed: on tablet_files.py's tablet; Shared among the parts and the data.
"""The installer's main process, from the interface's actions to the storage: every message checked against the format the interface
reads."""
import json
import os
import shutil
import threading
import time
from unittest import mock

from tablet_files import MODULES, Case, Fastboot, Release, Shell, sha, tablet
import account_recipe
import boot_slot
import disks
import feedback
from layout import LAYOUT_SYSTEMS, LEAST_GIB, shares
import setup_server as setup
import memory_check

SAMPLES = tablet.REPO / 'tooling/installer/ui/samples.jsonl'
NONE = type(None)


def collapse(items):
    return [item for at, item in enumerate(items) if not at or items[at - 1] != item]


class Protocol(Case):
    SCREENS = {
        'welcome': {'device': dict, 'version': (str, NONE), 'macos': (str, NONE), 'installed': (dict, NONE), 'modes': list,
                    'change': (dict, NONE), 'update_check': (dict, NONE), 'can_reboot_android': bool},
        'layouts': {'disk_gb': int, 'options': list, 'selected': str, 'region': str, 'regions': list},
        'account': {'error': (str, NONE)},
        'wifi': {'networks': list, 'connecting': (str, NONE), 'error': (str, NONE), 'download_mib': int,
                 'can_back': bool},
        'confirm': {'mode': str, 'erase': list, 'keep': list, 'sizes': list, 'minutes': int, 'reserved': list,
                    'change': (dict, NONE), 'target_version': (str, NONE)},
        'host_busy': {},
        'progress': {'battery': (int, NONE), 'charging': bool, 'mode': str, 'percent': int, 'eta_s': (int, NONE), 'steps': list},
        'done': {'mode': str, 'reboot_in': int, 'reserved': list, 'note': (str, NONE)},
        'error': {'step': str, 'detail': str, 'log': (str, NONE), 'can_reboot_android': bool},
    }
    DEVICE = {'model': str, 'ram_gb': int, 'disk_gb': int, 'battery': (int, NONE), 'charging': bool, 'systems': list}
    DATA = {'android_data', 'android_system', 'macos_data', 'windows_data', 'linux_data', 'shared_data', 'other_partitions', 'all'}
    STEPS = {'check', 'partition', 'download', 'assemble', 'boot'}
    MODES = {'update', 'reinstall-macos', 'install', 'restore-android', 'update-installer'}

    def check(self, line):
        self.assertNotIn('\n', line)
        message = json.loads(line)
        screen = message['screen']
        other = [message.pop(key) for key in ('version_from', 'version_to') if key in message]   # the line at the bottom of an update's pages
        self.assertTrue(screen != 'welcome' and all(isinstance(version, str) for version in other) if other else True, line)
        if screen == 'progress':
            self.assertTrue({'screen', *self.SCREENS[screen]} <= set(message))
            for key in ('stage', 'detail'):
                if message.get(key):
                    for lang in ('zh', 'en'):
                        self.assertTrue(message[key][lang])
            if 'fraction' in message:
                self.assertEqual(message['percent'], int(message['fraction'] * 100 + 1e-9))
        elif screen == 'error':
            allowed = {'screen', *self.SCREENS[screen], 'log_tail', 'feedback', 'stopped', 'reason'}   # stopped: the last run died (test_stopped_run.py)
            self.assertIs(message.get('stopped', True), True)
            self.assertNotEqual('reason' in message, 'stopped' in message, line)   # a failure always says its short reason
            self.assertIn(message.get('feedback', 'ready'), {'ready', 'sending', 'sent', 'failed', *(['offline'] if 'stopped' in message else [])})
            self.assertTrue({'screen', *self.SCREENS[screen]} <= set(message) <= allowed, line)
            if 'log_tail' in message:
                self.assertIsInstance(message['log_tail'], (str, NONE), 'error.log_tail')
        elif screen == 'welcome':
            allowed = {'screen', *self.SCREENS[screen], 'host_cached'}
            self.assertTrue({'screen', *self.SCREENS[screen]} <= set(message) <= allowed, line)
            if 'host_cached' in message:
                self.assertIsInstance(message['host_cached'], bool, 'welcome.host_cached')
        elif screen == 'confirm':
            allowed = {'screen', *self.SCREENS[screen], 'shared_choice'}
            self.assertTrue({'screen', *self.SCREENS[screen]} <= set(message) <= allowed, line)
            if 'shared_choice' in message:
                self.assertIsInstance(message['shared_choice'], dict, 'confirm.shared_choice')
        else:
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
                names = {name for name, *_ in option['parts']}
                self.assertEqual(names - {'shared'}, set(LAYOUT_SYSTEMS[option['id']]))
                self.assertEqual(option['parts'][-1][0], 'macos')   # the interface gives it the rest
                self.assertTrue(all(least is None or LEAST_GIB[name] == least <= gib for name, gib, least in option['parts']))
            self.assertEqual(message['regions'], list(account_recipe.REGIONS))
        elif screen == 'wifi':
            self.assertIn(message['error'], {'auth', 'dhcp', 'dns', 'proxy', 'timeout', None})
            for network in message['networks']:
                self.assertEqual(set(network), {'ssid', 'signal', 'secure'})
        elif screen in ('confirm', 'done'):
            self.assertLessEqual(set(message.get('erase', [])) | set(message.get('keep', [])), self.DATA)
            self.assertLessEqual(set(message['reserved']), {'windows', 'linux'})
        elif screen == 'progress':
            self.assertTrue(0 <= message['percent'] <= 100)
            timing = {'est_s', 'elapsed_s', 'step_eta_s'}
            for step in message['steps']:
                self.assertIn(step['id'], self.STEPS)
                self.assertIn(step['state'], {'pending', 'active', 'done'})
                self.assertIn(set(step) - {'id', 'state'} - timing, (set(), {'done_bytes', 'total_bytes', 'rate_bps'}))
                for key, kind in (('est_s', int), ('elapsed_s', int), ('step_eta_s', (int, NONE))):
                    if key in step:
                        self.assertIsInstance(step[key], kind, f'progress.step.{key}')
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
                       'connect) [ "$4" = right ] || { echo auth; exit 1; };;\nesac\n')
        net.chmod(0o755)
        reboots, marks = [], []
        release = Release(t)
        server, sent = self.server(t, net, release, reboot=reboots.append, mark=lambda: marks.append(1))
        secret = 'quoted"\\value'   # privacy-scan: ok (made up)
        actions = [dict(action='lang', value='en'), dict(action='mode', value='install'),
                   dict(action='layout', id='android-linux-macos', region='ja_JP', sizes=dict(android=100, linux=40)),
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
                         [[['linux', 40], ['android', 100]]] * 2)
        table = server.installer.table
        self.assertEqual({key: gib for key, gib in shares(table, 'android-linux-macos').items() if key != 'macos'},
                         dict(android=100, linux=40))
        progress = [m for m in messages if m['screen'] == 'progress']
        self.assertEqual([s['id'] for s in progress[0]['steps']], ['check', 'partition', 'download', 'assemble', 'boot'])
        fractions = [m['fraction'] for m in progress]
        self.assertEqual(fractions, sorted(fractions))
        self.assertEqual(fractions[-1], 1)
        self.assertLess(fractions[-2], 1)
        stages = [m['stage']['en'] for m in progress if m['stage']]
        for stage in ('Device checks', 'Partition table', 'Userland', 'EFI system partition', 'Boot image', 'Finalizing'):
            self.assertIn(stage, stages)
        self.assertTrue(any(' / ' in m['detail']['zh'] for m in progress if m['detail']))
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
                         {'android-macos': ['android', 64],
                          'android-windows-macos': ['android', 64],
                          'android-linux-macos': ['android', 100],
                          'android-windows-linux-macos': ['android', 64]})

    def test_what_is_erased_and_kept_is_said_before_it_starts(self):
        t = self.installed('android-linux-macos')
        server, sent = self.server(t)
        server.online = lambda: True
        self.assertEqual(self.check(sent[-1])['modes'], ['update', 'reinstall-macos', 'install', 'restore-android'])
        account = dict(action='default_account')
        said = {}
        for mode, more in (('install', [dict(action='layout', id='macos'), account]), ('update', []), ('restore-android', []),
                           ('reinstall-macos', [dict(action='layout', id='android-linux-macos'), account])):
            server.send(server.welcome())
            self.act(server, dict(action='mode', value=mode), *more)
            message = self.check(sent[-1])
            said[mode] = sorted(message['erase']), sorted(message['keep'])
        self.assertEqual(said, {
            'install': (['android_data', 'linux_data', 'macos_data'], []),
            'update': ([], ['android_data', 'android_system', 'linux_data', 'macos_data']),
            'restore-android': (['all'], ['android_system']),
            'reinstall-macos': (['macos_data'], ['android_data', 'android_system', 'linux_data'])})

    def test_windows_layout_flow_and_erase_keep(self):
        t = self.tablet()
        server, sent = self.server(t)
        server.online = lambda: True
        self.act(server, dict(action='mode', value='install'))
        layouts_msg = self.check(sent[-1])
        self.assertEqual([opt['id'] for opt in layouts_msg['options']], list(LAYOUT_SYSTEMS))
        full = next(opt for opt in layouts_msg['options'] if opt['id'] == 'android-windows-linux-macos')
        self.assertEqual([name for name, *_ in full['parts']], ['android', 'windows', 'linux', 'macos'])
        self.assertEqual(full['parts'][1][2], 32)
        self.act(server,
                 dict(action='layout', id='android-windows-linux-macos', region='zh_CN',
                      sizes=dict(android=64, windows=48, linux=48)),
                 dict(action='default_account'))
        confirm = self.check(sent[-1])
        self.assertEqual(confirm['reserved'], ['windows', 'linux'])
        self.assertEqual(confirm['sizes'][1:], [['linux', 48], ['windows', 48], ['android', 64]])
        self.act(server, dict(action='confirm'))
        done = self.check(sent[-1])
        self.assertEqual((done['screen'], done['reserved']), ('done', ['windows', 'linux']))
        self.assertEqual({k: v for k, v in shares(server.installer.table, 'android-windows-linux-macos').items() if k != 'macos'},
                         dict(android=64, windows=48, linux=48))
        self.assertIn(('erase', 'windows_data'), t.log)
        # Re-open on the installed 4-OS tablet and verify erase/keep lists + remembered sizes.
        again, sent2 = self.server(t)
        again.online = lambda: True
        self.assertEqual(self.check(sent2[-1])['installed']['layout'], 'android-windows-linux-macos')
        account = dict(action='default_account')
        said = {}
        for mode, more in (('install', [dict(action='layout', id='macos'), account]),
                           ('update', []),
                           ('restore-android', []),
                           ('reinstall-macos', [dict(action='layout', id='android-windows-linux-macos'), account])):
            again.send(again.welcome())
            self.act(again, dict(action='mode', value=mode), *more)
            msg = self.check(sent2[-1])
            said[mode] = sorted(msg['erase']), sorted(msg['keep'])
        self.assertEqual(said, {
            'install': (['android_data', 'linux_data', 'macos_data', 'windows_data'], []),
            'update': ([], ['android_data', 'android_system', 'linux_data', 'macos_data', 'windows_data']),
            'restore-android': (['all'], ['android_system']),
            'reinstall-macos': (['macos_data'], ['android_data', 'android_system', 'linux_data', 'windows_data'])})

    def test_the_account_is_asked_only_for_a_new_data_volume(self):
        server = setup.Server(lambda line: None, mark=lambda: None)
        server.probe = mock.Mock()
        server.layouts, server.confirm = lambda: dict(screen='layouts'), lambda: dict(screen='confirm')
        server.online = lambda: True
        server.send(dict(screen='welcome'))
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
            server.send(dict(screen='welcome'))
            self.act(server, dict(action='mode', value=mode))
            self.assertEqual(server.current()['screen'], 'confirm')

    def test_a_fault_outside_the_transaction_shows_the_error_screen(self):
        sent = []
        server = setup.Server(sent.append, net='/nonexistent/piano-net', mark=lambda: None)
        server.probe = mock.Mock(new_macos=lambda: None)
        server.send(dict(screen='welcome'))
        self.act(server, dict(action='mode', value='update'))
        error = self.check(sent[-1])
        self.assertEqual((error['screen'], error['step']), ('error', 'check'))
        self.assertIn('piano-net', error['detail'])

    def test_a_refusal_is_in_the_log_by_the_name_of_its_check(self):
        t = self.tablet()
        disks.Gpt(t.disk).sgdisk('--change-name=20:my metadata')
        t.table = None
        server, sent = self.server(t)
        error = self.check(sent[-1])
        self.assertEqual((error['screen'], error['step']), ('error', 'check'))
        self.assertIn('未写入任何数据', error['detail'])
        self.assertIn('nothing was written', error['detail'])
        self.assertIn('CHECK stop protected-partition step=check number=20 name=my_metadata first=36352 last=52735', server.log.text())

    def test_another_tools_partitions_are_named_before_a_clean_installation_erases_them(self):
        t = self.tablet()
        gpt, data = disks.Gpt(t.disk), t.parts['userdata']
        gpt.sgdisk('--delete=34', f'--new=34:{data["first"]}:{data["first"] + (32 << 18) - 1}', f'--typecode=34:{data["kind"]}',
                   '--change-name=34:userdata', f'--new=36:{data["first"] + (40 << 18)}:{data["last"]}', '--change-name=36:Basic data partition')
        t.table = None
        t.sysfs()
        server, sent = self.server(t)
        server.online = lambda: True
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='android-macos', region='en_GB'),
                 dict(action='default_account'))
        self.assertEqual(self.check(sent[-1])['erase'], ['android_data', 'other_partitions'])
        self.act(server, dict(action='confirm'))
        self.assertEqual(self.check(sent[-1])['screen'], 'done')
        self.assertIn('CHECK note partition-unknown number=36 name=Basic_data_partition', str(print.mock_calls))   # Case has print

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
        self.assertRegex(error['reason'], r'^download · RuntimeError · test_setup_server\.py:\d+$')   # nothing of the message, no uptime here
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
        self.assertEqual((self.check(sent[-1]), t.log), (dict(screen='host_busy'), before))
        driven.unlink()
        self.act(server, dict(action='confirm'))
        self.assertEqual(self.check(sent[-1]), dict(screen='done', mode='install', reboot_in=setup.REBOOT_SECONDS, reserved=[], note=None))
        # The retry carried on: the table and the ESP were not made twice.
        self.assertEqual([entry[0] for entry in t.log if entry[0] in ('table', 'mkfs.fat')], ['table', 'mkfs.fat'])

    def test_the_photo_of_an_error_or_an_update_says_enough(self):
        def reason(error, uptime=754):
            try:
                raise error
            except type(error) as seen:
                return setup.short_reason('download', seen, uptime)
        place = r' · test_setup_server\.py:\d+ · up 12:34$'
        for error, kind in ((OSError(28, 'No space left on device: /secret'), 'OSError 28'), (ValueError('secret'), 'ValueError'),
                            (setup.subprocess.CalledProcessError(4, ['sgdisk', 'secret']), 'CalledProcessError 4'),
                            (setup.urllib.error.URLError(OSError(101, 'secret')), 'URLError 101'),
                            (tablet.Refusal('secret', 'partition-order', saw='secret'), 'partition-order')):
            self.assertRegex(reason(error), '^download · ' + kind + place)
        t = self.installed('macos')
        server, sent = self.server(t)
        server.online = lambda: True
        server.esp['version'] = dict(version='0.0.9')
        self.act(server, dict(action='mode', value='update'))
        pages = [json.loads(line) for line in sent]
        self.assertEqual(pages[-1]['version_from'], '0.0.9')
        self.assertFalse([page for page in pages if page['screen'] == 'welcome' and 'version_from' in page])
        server.esp['version'] = dict(version=server.release['version'])
        server.send(server.confirm())
        self.assertNotIn('version_from', json.loads(sent[-1]))   # a repair: one version

    def test_slot_b_refusal_and_restore_android_done_note_reboot_to_bootloader(self):
        t = self.tablet()
        t.slots = 'SLOTS active=a android=b vendor_boot_a=-'
        reboots = []
        server, sent = self.server(t, reboot=reboots.append)
        server.online = lambda: True
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='android-macos'),
                 dict(action='default_account'), dict(action='confirm'))
        error = self.check(sent[-1])
        self.assertEqual((error['screen'], error['step'], error['can_reboot_android']), ('error', 'check', False))
        self.assertEqual(error['detail'], tablet.ON_B)   # all of it: the command for a computer, as there is no button
        self.assertIn('fastboot --set-active=b && fastboot reboot', error['detail'])
        self.assertNotIn('重启到澎湃 OS', error['detail'])
        self.assertEqual(t.log, [])

        # Restore Android on Slot B finishes with note='slot-b', reboot_in=0, and Reboot goes to reboot-bootloader.
        t_inst = self.installed('android-macos')
        t_inst.slots = 'SLOTS active=a android=b vendor_boot_a=-'
        reboots.clear()
        server2, sent2 = self.server(t_inst, reboot=reboots.append)
        self.act(server2, dict(action='mode', value='restore-android'), dict(action='confirm'))
        done = self.check(sent2[-1])
        self.assertEqual(done, dict(screen='done', mode='restore-android', reboot_in=0, reserved=[], note='slot-b'))
        self.act(server2, dict(action='reboot'))
        self.assertEqual(reboots, ['reboot-bootloader'])

    def test_the_last_screen_says_when_slot_a_may_not_start_and_restarts_into_fastboot(self):
        for report, note, reboot in ((boot_slot.NOT_ACTIVE, 'inactive', 'reboot-bootloader'), (boot_slot.WARNING, 'unmarked', 'reboot')):
            with self.subTest(note):
                reboots = []
                server, sent = self.server(self.installed('android-macos'), reboot=reboots.append)
                server.online = lambda: True
                simple = Shell.simple

                def fails(shell, words):
                    return report.format('No space left on device') if words[0] == 'python3' else simple(shell, words)
                with mock.patch.object(Shell, 'simple', fails):
                    self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos', region='en_GB'),
                             dict(action='default_account'), dict(action='confirm'))
                done = self.check(sent[-1])
                self.assertEqual((done['screen'], done['note'], done['reboot_in']), ('done', note, 0))
                self.act(server, dict(action='reboot'))
                self.assertEqual(reboots, [reboot])

    def test_the_network_can_be_changed_before_a_check(self):
        t = self.installed()
        net = self.folder / 'piano-net'
        net.write_text('#!/bin/sh\ncase "$1" in\nscan) echo \'{"ssid":"home","signal":3,"secure":true}\';;\n'
                       'status) echo \'{"state":"COMPLETED","ip":"192.0.2.2"}\';;\nconnect) exit 0;;\nesac\n')
        net.chmod(0o755)
        server, sent = self.server(t, net)
        server.online = lambda: True
        calls, seen = [], threading.Event()
        def latest():
            calls.append(1)
            seen.set()
            return None
        server.latest_release = latest
        self.act(server, dict(action='change_network'))
        self.assertEqual((json.loads(sent[-1])['screen'], server.mode, calls), ('wifi', 'check-update', []))
        self.act(server, dict(action='wifi_connect', ssid='home', psk='right', proxy=''))
        self.assertTrue(seen.wait(5))
        for _ in range(500):   # its answer comes after SEEN, and server.checking says nothing here
            shown = [line for line in map(self.check, list(sent)) if line['screen'] == 'welcome']
            if shown and shown[-1]['update_check']['state'] != 'checking':
                break
            time.sleep(0.01)
        self.assertEqual(calls, [1])
        self.assertEqual(shown[-1]['update_check']['state'], 'up_to_date')

    def test_a_low_battery_stops_before_anything_is_written(self):
        t = self.tablet()
        reboots = []
        server, sent = self.server(t, reboot=reboots.append)
        server.online = lambda: True
        t.power(20, False)
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos'), dict(action='default_account'))
        t.changes = 0
        self.act(server, dict(action='confirm'))
        error = self.check(sent[-1])
        self.assertEqual((error['screen'], error['step'], error['can_reboot_android'], t.changes), ('error', 'check', True, 0))
        self.act(server, dict(action='reboot_android'))
        self.assertEqual(reboots, ['reboot'])
        self.assertEqual(t.changes, 0)

    def test_recovery_during_update_preview_restores_read_only_access(self):
        t = self.installed()
        server, sent = self.server(t)
        staged = t.data('esp') / tablet.SCAN / 'disk.json.NEW'
        staged.write_bytes(b'pending')
        recover = mock.Mock(side_effect=RuntimeError('could not recover'))
        server.options['assembly']['resume'] = recover
        self.act(server, dict(action='mode', value='update'))
        self.assertEqual(self.check(sent[-1])['detail'], 'could not recover')
        self.assertFalse(server.probe.channel.writable)
        self.assertFalse(server.probe.esp_checked)

    def test_progress_refreshes_battery_and_power(self):
        t = self.tablet()
        server, sent = self.server(t)
        server.mode = 'install'
        server.progress = server.new_progress()
        for level, plugged in ((74, False), (75, True), (None, True), (0, False)):
            t.power(level or 0, plugged)
            if level is None:
                (t.root / 'sys/class/power_supply/battery/capacity').unlink()
            server.show_progress()
            frame = self.check(sent[-1])
            self.assertEqual((frame['battery'], frame['charging']), (level, plugged))

    def test_host_takes_over_during_a_release_check(self):
        waiting, reboots = threading.Event(), []

        def latest():
            waiting.wait(10)
            return dict(version='9.0.0')
        server, sent = self.server(self.tablet(), latest_release=latest, reboot=reboots.append)
        server.online = lambda: True
        watch = threading.Thread(target=server.watch_host, daemon=True)
        watch.start()
        self.act(server, dict(action='check_update'))
        check = server.checking
        server.probe.path(setup.HOST).touch()
        watch.join(10)
        self.assertEqual(self.check(sent[-1]), dict(screen='host_busy'))
        shown = len(sent)
        waiting.set()
        check.join(10)
        for kind in ('reboot', 'poweroff', 'confirm', 'back', 'wifi_scan', 'check_update'):
            server.handle(dict(action=kind))
        self.assertEqual({self.check(line)['screen'] for line in sent[shown:]}, {'host_busy'})
        self.assertEqual(reboots, [])

    def test_host_leaves_local_transaction_and_result_alone(self):
        working, reboots = threading.Event(), []
        server, sent = self.server(self.tablet(), reboot=reboots.append)
        server.worker = threading.Thread(target=working.wait, daemon=True)
        server.worker.start()
        server.probe.path(setup.HOST).touch()
        server.watch_host()
        server.handle(dict(action='reboot'))
        self.assertEqual((len(sent), reboots), (1, []))
        working.set()
        server.worker.join()
        server.send(dict(screen='done'))
        server.watch_host()
        server.handle(dict(action='reboot'))
        self.assertEqual((len(sent), reboots), (2, ['reboot']))

    def test_the_page_says_that_the_memory_is_tested_and_then_shows_the_work_again(self):
        t = self.tablet()
        release, seen = Release(t), []
        assemble = release.assemble

        def suspects(**options):
            options['release'].status('apple', 2, 4)
            memory_check.suspect()
            seen.append(json.loads(sent[-1])['detail']['en'])
            memory_check.suspect()
            memory_check.again('a piece')
            seen.append(json.loads(sent[-1])['detail']['en'])
            return assemble(**options)
        release.assemble = suspects
        server, sent = self.server(t, release=release)
        server.online = lambda: True
        with mock.patch.object(memory_check, 'test', lambda: seen.append(json.loads(sent[-1])['detail']['en'])):
            self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos', region='en_GB'),
                     dict(action='default_account'), dict(action='confirm'))
        self.assertEqual({key: self.check(sent[-1])[key] for key in ('screen', 'note', 'reboot_in')}, dict(screen='done', note='memory', reboot_in=0))
        self.assertEqual(seen, ['This tablet returned wrong data; testing its free memory and slowing it down, about a minute',
                                'Fetching and verifying system files · 2 / 4', 'Data went wrong on this tablet; doing the wrong parts again'])

    def interrupt_download(self, cleanup_error=False):
        t = self.tablet()
        release = Release(t)
        assemble = release.assemble

        def slow(**kwargs):
            server.handle(dict(action='change_network'))
            server.handle(dict(action='change_network'))
            if cleanup_error:
                run = server.probe.channel.run

                def fail_restore(command, *args, **kwargs):
                    if command.startswith('blockdev --setro'):
                        raise RuntimeError('could not restore read-only')
                    return run(command, *args, **kwargs)
                server.probe.channel.run = fail_restore
            if kwargs['release'].progress('download', 1, 2) is False:
                raise InterruptedError('download interrupted')

        def resume(**kwargs):
            self.assertIsNone(kwargs['release'].progress('download', 1, 2))
            server.step('assemble')
            server.handle(dict(action='change_network'))
            self.assertFalse(server.network_change.is_set())
            return assemble(**kwargs)

        release.assemble = slow
        server, sent = self.server(t, release=release)
        server.online = lambda: True
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos', region='en_GB'),
                 dict(action='default_account'), dict(action='confirm'))
        server.options['assembly']['assemble'] = resume
        return server, sent, t

    def test_change_network_waits_for_cleanup_and_confirmation(self):
        server, sent, t = self.interrupt_download()
        self.assertEqual(self.check(sent[-1])['screen'], 'wifi')
        self.assertFalse(server.probe.channel.writable)
        self.assertFalse((server.installer.work / 'recipe.toml').exists())
        before = list(t.log)
        with mock.patch.dict(os.environ), mock.patch('socket.create_connection'):
            self.act(server, dict(action='wifi_connect', ssid='other', proxy='proxy.example:8080'))
            self.assertEqual(os.environ['https_proxy'], 'http://proxy.example:8080')
            self.assertEqual((self.check(sent[-1])['screen'], t.log), ('confirm', before))
            self.act(server, dict(action='confirm'))
        self.assertEqual(self.check(sent[-1])['screen'], 'done')
        self.assertTrue(server.installer.resumed)
        self.assertFalse(any(e[0] in ('table', 'mkfs.fat') for e in t.log[len(before):]))
        self.assertFalse(server.probe.channel.writable)

    def test_back_from_wifi_before_and_after_partitioning(self):
        t = self.tablet()
        release = Release(t)
        release.assemble = mock.Mock(side_effect=RuntimeError('download stopped'))
        server, sent = self.server(t, release=release)
        server.online = lambda: False
        shown = lambda: json.loads(sent[-1])   # noqa: E731
        self.act(server, dict(action='check_update'))
        self.assertTrue(self.check(sent[-1])['can_back'])
        self.act(server, dict(action='back'))
        self.assertEqual(shown()['screen'], 'welcome')
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos', region='en_GB'),
                 dict(action='default_account'), dict(action='wifi_scan'))
        self.assertTrue(shown()['can_back'])
        self.act(server, dict(action='back'))
        self.assertEqual((shown()['screen'], t.log), ('account', []))
        self.act(server, dict(action='default_account'))
        with mock.patch.dict(os.environ), mock.patch.object(server, 'piano_net'):
            self.act(server, dict(action='wifi_connect', ssid='home'))
        self.act(server, dict(action='confirm'))
        self.assertEqual((shown()['screen'], shown()['step']), ('error', 'download'))
        server.online = lambda: True
        self.act(server, dict(action='back'))   # Retry
        self.assertEqual(shown()['screen'], 'confirm')
        self.act(server, dict(action='back'))   # the Wi-Fi screen from before the write
        self.assertEqual((shown()['screen'], shown()['can_back']), ('wifi', False))

    def test_back_after_a_retry_without_a_network(self):
        t = self.tablet()
        server, sent = self.server(t)
        server.options['assembly']['preflight'] = mock.Mock(side_effect=RuntimeError('no kernel'))
        server.online = lambda: True
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos'), dict(action='default_account'),
                 dict(action='confirm'))
        self.assertEqual(json.loads(sent[-1])['step'], 'check')
        server.online = lambda: False
        self.act(server, dict(action='back'))   # Retry
        self.assertEqual(json.loads(sent[-1])['screen'], 'wifi')
        with mock.patch.dict(os.environ), mock.patch.object(server, 'piano_net'):
            self.act(server, dict(action='wifi_connect', ssid='home'))
        shown = []
        while len(server.history) > 1:
            shown.append(json.loads(sent[-1])['screen'])
            self.act(server, dict(action='back'))
        self.assertEqual(shown, ['confirm', 'wifi', 'account', 'layouts'])

    def test_a_tap_made_on_the_screen_before_does_nothing(self):
        server, sent = self.server(self.tablet())
        server.online = lambda: True
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='macos'), dict(action='default_account'))
        self.assertEqual(json.loads(sent[-1])['screen'], 'confirm')
        count = len(sent)
        with mock.patch.object(server, 'piano_net', side_effect=AssertionError('the network was touched')):
            self.act(server, dict(action='wifi_scan'), dict(action='wifi_connect', ssid='home'), dict(action='check_update'),
                     dict(action='mode', value='restore-android'))
        self.assertEqual((len(sent), server.mode), (count, 'install'))

    def test_same_system_update_reuses_only_the_download_directory(self):
        t = self.installed()
        release = Release(t, version='0.3.0')
        update = release.update
        attempts = []

        def interrupted(**kwargs):
            part = kwargs['downloads'] / 'kernel.part'
            attempts.append(server.installer.work)
            if len(attempts) == 1:
                part.write_bytes(b'first range')
                server.handle(dict(action='change_network'))
                if kwargs['release'].progress('download', 1, 2) is False:
                    raise InterruptedError('download interrupted')
            self.assertEqual(part.read_bytes(), b'first range')
            return update(**kwargs)

        release.update = interrupted
        server, sent = self.server(t, release=release)
        server.online = lambda: True
        self.act(server, dict(action='mode', value='update'), dict(action='confirm'))
        self.assertEqual(self.check(sent[-1])['screen'], 'wifi')
        with mock.patch.dict(os.environ):
            self.act(server, dict(action='wifi_connect', ssid='other'), dict(action='confirm'))
        self.assertEqual(self.check(sent[-1])['screen'], 'done')
        self.assertNotEqual(attempts[0], attempts[1])

    def test_change_network_does_not_hide_cleanup_failure(self):
        _, sent, _ = self.interrupt_download(cleanup_error=True)
        error = self.check(sent[-1])
        self.assertEqual((error['screen'], error['detail']), ('error', 'could not restore read-only'))

    def boot_tablet(self, mask):
        t = self.installed()
        menu = t.data('esp') / tablet.MENU
        menu.write_text(menu.read_text().replace('default = "macos"', 'default = "macos" # keep') +
                        '[[entry]]\nid = "linux"\ntype = "linux"\ntitle = "Ubuntu"\n[extra]\ndefault = "other"\n')
        chosen = t.root / 'proc/device-tree/chosen'
        chosen.mkdir(parents=True)
        (chosen / 'piano,installed-os').write_bytes(mask.to_bytes(4, 'big'))
        return t

    def test_default_changes_only_the_menu_default(self):
        for mask, target in ((6, 'android'), (14, 'linux')):
            t, reboots = self.boot_tablet(mask), []
            before = t.files()
            server, sent = self.server(t, reboot=reboots.append)
            self.act(server, dict(action='default_system', value='macos'))
            self.assertFalse(server.probe.channel.checked)
            self.act(server, dict(action='default_system', value=target))
            boot = self.check(sent[-1])['installed']['boot']
            self.assertEqual((boot['default'], boot['saved'], reboots), (target, True, []))
            before[tablet.MENU] = before[tablet.MENU].replace(b'default = "macos"', f'default = "{target}"'.encode())
            self.assertEqual(t.files(), before)
            self.assertEqual(len(server.probe.channel.checked), 1)
            self.assertFalse(server.probe.channel.writable)
            self.act(server, dict(action='reboot'))
            self.assertEqual(reboots, ['reboot'])

    def test_missing_download_metadata_preserves_menu_and_device_identity(self):
        t = self.boot_tablet(6)
        (t.root / 'etc/piano-installer.json').unlink()
        server, sent = self.server(t)
        self.assertTrue(server.esp['identity'])
        self.assertFalse(server.esp['environment'])
        self.assertEqual(self.check(sent[-1])['installed']['boot']['default'], 'macos')

    def test_default_choices_follow_boot_menu_inventory(self):
        for mask in (4, 6):
            t = self.boot_tablet(mask)
            menu = t.data('esp') / tablet.MENU
            menu.write_text(tablet.menu_config.set_default_system(menu.read_text(), 'linux'))
            server, sent = self.server(t)
            boot = self.check(sent[-1])['installed'].get('boot')
            self.assertEqual(boot, None if mask == 4 else dict(systems=['macos', 'android'], default='macos'))
            for value in ('linux', 'maint-linux', 'reset'):
                self.act(server, dict(action='default_system', value=value))
            self.assertFalse(server.probe.channel.checked)

    def test_failed_default_write_keeps_the_live_menu(self):
        for failure in ('power', 'fsync', 'readback'):
            t = self.boot_tablet(6)
            before = t.files()[tablet.MENU]
            server, sent = self.server(t)
            if failure == 'power':
                t.power(1, False)
            with mock.patch.object(os, 'fsync', side_effect=OSError('disk full') if failure == 'fsync' else None), \
                    mock.patch.object(shutil, 'copyfileobj', (lambda src, out, size: out.write(b'wrong')) if failure == 'readback' else
                                      shutil.copyfileobj):
                self.act(server, dict(action='default_system', value='android'))
            error = self.check(sent[-1])
            self.assertEqual(error['screen'], 'error')
            self.assertIn({'power': 'Battery', 'fsync': 'disk full', 'readback': 'keeps returning wrong data (unixnu.toml.tmp)'}[failure], error['detail'])
            self.assertEqual(t.files()[tablet.MENU], before)
            self.assertFalse(server.probe.channel.writable)
            self.act(server, dict(action='retry'))
            self.assertEqual(self.check(sent[-1])['installed']['boot']['default'], 'macos')

    def test_retry_reprobes_after_default_rename(self):
        server, sent = self.server(self.boot_tablet(6))
        with mock.patch.object(server.probe, 'read_esp', return_value={}):
            self.act(server, dict(action='default_system', value='android'))
            self.assertEqual(self.check(sent[-1])['screen'], 'error')
        self.act(server, dict(action='retry'))
        boot = self.check(sent[-1])['installed']['boot']
        self.assertEqual(boot['default'], 'android')
        self.assertNotIn('saved', boot)

    def test_update_counts_only_needed_archives_and_missing_environment(self):
        t = self.installed()
        server, sent = self.server(t)
        server.release['archive_sizes'] = {f'piano-prebuilt-{role}.tar.zst': mib << 20 for role, mib in
                                           [('kernel', 8), ('kexts', 3), ('setup', 4), ('userland', 22)]}
        kernel = tablet.fields(tablet.macos_release.PINS)['members']
        size = next(m['size'] for m in kernel if m['component'] == 'KernelCache') + (15 << 20)
        self.act(server, dict(action='mode', value='update'))
        self.assertEqual(self.check(sent[-1])['download_mib'], size >> 20)
        (t.data('esp') / server.probe.own_env()[1] / 'Image').unlink()
        server.esp = server.probe.read_esp()
        self.assertEqual(server.download_bytes(), size + tablet.board.BOOT_BYTES)

    def test_the_network_can_be_changed_after_a_failed_check_and_probe_cleans_up(self):
        t = self.installed()
        net = self.folder / 'piano-net'
        net.write_text('#!/bin/sh\ncase "$1" in\nscan) echo \'{"ssid":"home","signal":3,"secure":true}\';;\n'
                       'status) echo \'{"state":"COMPLETED","ip":"192.0.2.2"}\';;\nconnect) exit 0;;\nesac\n')
        net.chmod(0o755)
        release = Release(t)
        shell = Shell(t)
        fb = Fastboot(shell, tablet.CFG['disk'])
        sent = []
        with mock.patch.object(tablet.macos_release, 'release', lambda: release.macos):
            server = setup.Server(sent.append, installer=tablet.TabletInstaller, net=str(net),
                                  release=dict(version='0.2.0', macos=release.macos),
                                  installer_options=dict(shell=shell, fastboot=fb, assembly=release.module()),
                                  reboot=lambda a: None, mark=lambda: None)
            server.start()
            first_probe_work = server.probe.work
            self.assertTrue(first_probe_work.is_dir())
            server.start()
            self.assertFalse(first_probe_work.exists())
            self.addCleanup(server.probe.cleanup)

            # 1) First update check fails (e.g. GitHub blocked without proxy).
            done = threading.Event()
            attempts = []

            def flaky_latest():
                attempts.append(os.environ.get('https_proxy', ''))
                try:
                    if len(attempts) == 1:
                        raise OSError('Network unreachable')
                    return dict(version='1.1.0', tag='v1.1.0',
                                sums_url='https://example.invalid/PREBUILT-SHA256SUMS',
                                image_url='https://example.invalid/installer.img')
                finally:
                    done.set()

            server.latest_release = flaky_latest
            self.act(server, dict(action='check_update'))
            self.assertTrue(done.wait(5))
            for _ in range(500):   # its answer comes after DONE, and server.checking says nothing here
                err_welcome = self.check(sent[-1])
                if (err_welcome.get('update_check') or {}).get('state') != 'checking':
                    break
                time.sleep(0.01)
            self.assertEqual((err_welcome['screen'], err_welcome['update_check']['state']), ('welcome', 'error'))

            # 2) User taps "Change network or proxy" from that failed update check screen, sets proxy, and check reruns into confirm!
            done.clear()
            self.act(server, dict(action='change_network'))
            self.assertEqual(self.check(sent[-1])['screen'], 'wifi')
            with mock.patch.dict(os.environ), mock.patch('socket.create_connection'):
                self.act(server, dict(action='wifi_connect', ssid='home', psk='right', proxy='192.0.2.10:7890'))
                self.assertTrue(done.wait(5))
                for _ in range(200):   # its answer comes after DONE, and server.checking says nothing here
                    if self.check(sent[-1])['screen'] == 'confirm':
                        break
                    time.sleep(0.01)
            self.assertEqual(attempts, ['', 'http://192.0.2.10:7890'])
            confirm = self.check(sent[-1])
            self.assertEqual((confirm['screen'], confirm['mode'], confirm['target_version']),
                             ('confirm', 'update-installer', '1.1.0'))
            self.assertEqual(json.loads(sent[-1])['version_to'], '1.1.0')

    def test_no_android_kernel_tablet_offers_non_android_layouts_and_installs_standalone_macos(self):
        t = self.tablet()
        flashed_installer = (b'ANDROID!' + bytes(56) + b'rdinit=/init piano.installer=1\x00').ljust(len(t.boot()), b'\0')
        (t.root / 'dev/disk/by-partlabel/boot_a').write_bytes(flashed_installer)
        server, sent = self.server(t)
        server.online = lambda: True
        self.assertFalse(server.can_reboot_android())
        self.act(server, dict(action='mode', value='install'))
        layouts_msg = self.check(sent[-1])
        self.assertEqual(layouts_msg['selected'], 'macos')
        self.assertEqual([opt['id'] for opt in layouts_msg['options']],
                         ['macos', 'windows-macos', 'linux-macos', 'windows-linux-macos'])
        self.act(server, dict(action='layout', id='macos', region='zh_CN'),
                 dict(action='default_account'), dict(action='confirm'))
        done = self.check(sent[-1])
        self.assertEqual((done['screen'], done['mode']), ('done', 'install'))
        self.assertTrue(t.boot().startswith(b'standalone uefi0.2.0 '))

    def test_error_screen_includes_redacted_log_tail_for_on_screen_view_log(self):
        t = self.tablet()
        server, sent = self.server(t)
        fake_serial = 'deadbeef01234567'   # privacy-scan: ok (synthetic hex)
        server.report(f'androidboot.serialno={fake_serial}')
        server.fail('assemble', ValueError('Android partitions do not hold PianoVideo/vpu35_4v.mbn'))
        err = self.check(sent[-1])
        self.assertEqual((err['screen'], err['step']), ('error', 'assemble'))
        self.assertIn('PianoVideo/vpu35_4v.mbn', err['log_tail'])
        self.assertNotIn(fake_serial, err['log_tail'])
        self.assertIn('serialno=<redacted>', err['log_tail'])

    def test_a_failure_logs_what_the_kernel_said_of_the_storage(self):
        t = self.tablet()
        server, sent = self.server(t)
        t.dmesg = '\n'.join([
            '[    0.000000] Kernel command line: root=/dev/sda androidboot.serialno=fixture',
            *(f'[   20.{n:06d}] sd 0:0:0:0: [sda] tag#{n} old' for n in range(70)),
            '[   30.000000] input: gpio-keys as /devices/platform/gpio-keys/input/input0',
            '[  318.900000] ufshcd-qcom 1d84000.ufshc: UPIU TR: 00000000: 01 02 03 04',
            '[  318.900001] ufshcd-qcom 1d84000.ufshc: No record of pa_err',
            '[  319.000000] sd 0:0:0:0: [sda] tag#7 FAILED Result: hostbyte=DID_OK driverbyte=DRIVER_OK cmd_age=3s',
            '[  319.000001] sd 0:0:0:0: [sda] tag#7 Sense Key : Medium Error [current]',
            '[  319.000002] I/O error, dev sda, sector 12345678 op 0x1:(WRITE) flags 0x0 phys_seg 1 prio class 2',
            '[  320.000000] Out of memory: Killed process 77 (python3)'])
        server.fail('download', OSError(5, 'Input/output error'))
        log = server.log.text()
        kernel = log[log.index(' KERNEL storage and memory, up 321.50 s\n'):log.index(' ERROR ')].splitlines()[1:-1]
        self.assertEqual([line[15:] for line in kernel[-4:]], [line[15:] for line in t.dmesg.splitlines()[-4:]])
        self.assertEqual(len(kernel), setup.KERNEL_LINES)
        for noise in ('command line', 'gpio-keys', 'UPIU TR', 'No record'):
            self.assertNotIn(noise, ''.join(kernel))
        self.assertIn('Input/output error', self.check(sent[-1])['log_tail'])
        # A kernel log that cannot be read is no second failure.
        with mock.patch.object(server.probe.channel, 'run', side_effect=RuntimeError('dmesg: not permitted')):
            server.report(server.kernel_report())
        self.assertIn('KERNEL not read: dmesg: not permitted', server.log.text())

    def test_the_log_names_the_storage_part_once_and_no_identity(self):
        t = self.tablet()
        host = t.root / 'sys/devices/platform/soc@0/1d84000.ufs'
        unit = host / 'host0/target0:0:0/0:0:0:0'
        for place, text in {
                unit / 'vendor': 'SKhynix ', unit / 'model': 'HN8T05DEHKX073  ', unit / 'rev': 'A042', unit / 'queue_depth': '31',
                unit / 'wwid': 'naa.fixture', unit / 'scsi_disk/0:0:0:0/provisioning_mode': 'unmap',
                unit / 'block/sda/queue/discard_max_bytes': '4294967296', unit / 'block/sda/queue/discard_granularity': '1048576',
                unit / 'block/sda/mq/0/nr_tags': '63', unit / 'block/sda/mq/1/nr_tags': '63',
                host / 'device_descriptor/specification_version': '0x0310', host / 'device_descriptor/queue_depth': '0x20',
                host / 'string_descriptors/serial_number': 'fixture-serial', host / 'auto_hibern8': '150000',
                host / 'power_info/gear': 'HS_GEAR4', host / 'power_info/lane': '2', host / 'power_info/rate': 'HS_RATE_B',
                t.root / 'sys/module/ufshcd_core/parameters/use_mcq_mode': 'Y'}.items():
            place.parent.mkdir(parents=True, exist_ok=True)
            place.write_text(text + '\n')
        (unit / 'block/sda/device').symlink_to(unit)
        (t.root / 'sys/class/block/sda').symlink_to(unit / 'block/sda')
        whole = t.root / 'dev/disk/internal'
        whole.unlink(missing_ok=True)
        (t.root / 'dev/sda').touch()
        whole.symlink_to(t.root / 'dev/sda')
        line = setup.storage_line(lambda name: t.root / name.lstrip('/'))
        self.assertEqual(line, 'CHECK note storage vendor=SKhynix model=HN8T05DEHKX073 rev=A042 spec=0x0310 device_queue=0x20 queue=31 '
                               'hw_queues=2 mcq=Y gear=HS_GEAR4 lane=2 rate=HS_RATE_B auto_hibern8=150000 provisioning=unmap '
                               'discard_max_bytes=4294967296 discard_granularity=1048576')
        self.assertEqual(feedback.sanitize(line, []), line)   # a report keeps it
        # What the kernel does not say is a dash, and the session goes on.
        server, sent = self.server(self.tablet())
        server.start()
        self.assertEqual(server.log.text().count('CHECK note storage vendor=- '), 1)

    def test_offline_ready_skips_wifi_completely_for_update_and_install(self):
        # 1) Offline update when Shared/RAM cache holds 100% of verified artifacts: no Wi-Fi prompt, no piano-net invocation!
        t_inst = self.installed()
        release = Release(t_inst, version='1.2.0')
        mod = release.module()
        mod['offline_ready'] = lambda mode, **kw: True
        server, sent = self.server(t_inst, net='/nonexistent/piano-net', release=release)
        server.options['assembly']['offline_ready'] = mod['offline_ready']
        server.online = lambda: False
        self.act(server, dict(action='mode', value='update'), dict(action='confirm'))
        screens = collapse([self.check(line)['screen'] for line in sent])
        self.assertEqual(screens, ['welcome', 'confirm', 'progress', 'done'])
        self.assertNotIn('wifi', screens)

        # 2) Offline clean install when USB / host RAM cache holds 100% of verified artifacts: skips Wi-Fi too!
        t_clean = self.tablet()
        release2 = Release(t_clean, version='1.2.0')
        server2, sent2 = self.server(t_clean, net='/nonexistent/piano-net', release=release2)
        server2.options['assembly']['offline_ready'] = lambda mode, **kw: mode == 'install'
        server2.online = lambda: False
        self.act(server2, dict(action='mode', value='install'),
                 dict(action='layout', id='macos', region='zh_CN'),
                 dict(action='default_account'), dict(action='confirm'))
        screens2 = collapse([self.check(line)['screen'] for line in sent2])
        self.assertEqual(screens2, ['welcome', 'layouts', 'account', 'confirm', 'progress', 'done'])

    def test_host_usb_cache_handoff_releases_host_busy_and_sets_welcome_badge(self):
        t = self.installed()
        server, sent = self.server(t)
        host_cache = t.root / 'run/piano/cache'
        host_file = server.probe.path(setup.HOST)
        done_file = server.probe.path(setup.HOST_CACHE_DONE)
        host_file.parent.mkdir(parents=True, exist_ok=True)
        done_file.parent.mkdir(parents=True, exist_ok=True)

        self.assertNotIn('host_cached', self.check(sent[-1]))
        host_file.touch()
        server.watch_host()
        self.assertEqual(self.check(sent[-1]), dict(screen='host_busy'))

        host_cache.mkdir(parents=True, exist_ok=True)
        (host_cache / 'CACHE-READY').write_text('ok\n')
        host_file.unlink()
        done_file.touch()
        server.finish_host_handoff()
        welcome = self.check(sent[-1])
        self.assertEqual((welcome['screen'], welcome.get('host_cached')), ('welcome', True))

    def watched(self, server, sent, screen, seconds=5):
        """Runs the watcher of a computer's import until SCREEN is shown, or SECONDS."""
        watch = threading.Thread(target=server.watch_host_handoff, daemon=True)
        watch.start()
        end = time.monotonic() + seconds
        while time.monotonic() < end and self.check(sent[-1])['screen'] != screen:
            time.sleep(0.05)
        server.stopping = True
        watch.join(10)
        return self.check(sent[-1])['screen']

    def test_a_computer_that_was_there_before_the_interface_does_not_hold_the_tablet(self):
        # The import can begin before the interface is up: start() then reads nothing of the tablet.
        t = self.installed()
        path = Shell(t).path
        for name in (setup.HOST, setup.HOST_CACHE + '/CACHE-READY'):
            path(name).parent.mkdir(parents=True, exist_ok=True)
        path(setup.HOST).touch()
        server, sent = self.server(t)
        self.assertEqual((self.check(sent[-1]), server.probe), (dict(screen='host_busy'), None))
        path(setup.HOST_CACHE + '/CACHE-READY').touch()
        path(setup.HOST).unlink()
        path(setup.HOST_CACHE_DONE).touch()
        self.assertEqual(self.watched(server, sent, 'welcome'), 'welcome')
        self.assertTrue(self.check(sent[-1])['host_cached'])
        self.act(server, dict(action='mode', value='update'))
        self.assertNotEqual(self.check(sent[-1])['screen'], 'error')

    def test_an_import_that_stops_in_the_middle_gives_the_tablet_back(self):
        for age, cache, ready, screen in ((setup.HOST_IMPORT_SECONDS, True, False, 'welcome'),
                                          (setup.HOST_IMPORT_SECONDS - 5, True, False, 'host_busy'),
                                          (setup.HOST_IMPORT_SECONDS, True, True, 'welcome'),   # there again after a whole import
                                          (900, False, False, 'host_busy')):   # a session without a cache folder may run one long command
            with self.subTest(age=age, cache=cache, ready=ready):
                t = self.installed()
                server, sent = self.server(t)
                path = server.probe.path
                if cache:
                    path(setup.HOST_CACHE + '/uefi').mkdir(parents=True, exist_ok=True)
                    path(setup.HOST_CACHE + '/uefi/' + 'a' * 64 + '.part').write_bytes(b'half')
                if ready:
                    path(setup.HOST_CACHE + '/CACHE-READY').touch()
                for name, text in ((setup.HOST_ACTIVE, '100'), ('/proc/uptime', f'{100 + age}.25 7.00')):
                    path(name).parent.mkdir(parents=True, exist_ok=True)
                    path(name).write_text(text)
                path(setup.HOST).touch()
                server.watch_host()
                self.assertEqual(self.check(sent[-1]), dict(screen='host_busy'))
                self.assertEqual(self.watched(server, sent, 'welcome', 5 if screen == 'welcome' else 1.5), screen)
                self.assertEqual(path(setup.HOST).exists(), screen == 'host_busy')

    def test_single_flow_unattended_auto_update_consumes_intent_once_and_cleans_esp_cache(self):
        # Simulate macOS pre-reboot staging on hidden ESP: EFI/UniXNU/Cache + EFI/UniXNU/Installer/work/auto-update.json.
        t = self.installed('android-macos')
        esp_root = t.data('esp')
        (esp_root / 'EFI/UniXNU/Cache').mkdir(parents=True, exist_ok=True)
        (esp_root / 'EFI/UniXNU/Cache/piano-prebuilt-kernel.tar.zst').write_bytes(b'staged-cache-to-delete')
        cache = esp_root / 'EFI/UniXNU/Cache'
        for rel in ('uefi/' + 'a' * 64, 'apple/26C91/KernelCache'):
            (cache / rel).parent.mkdir(parents=True, exist_ok=True)
            (cache / rel).write_bytes(b'staged')
        auto_path = esp_root / 'EFI/UniXNU/Installer/work/auto-update.json'
        auto_path.parent.mkdir(parents=True, exist_ok=True)
        auto_path.write_text(json.dumps({
            'mode': 'update',
            'version': '1.2.0',
            'manifest_sha256': '1' * 64,
            'source': 'macos-stage',
        }))
        # The environment that runs is another build of 1.2.0 than the staged one: the update goes on.
        (t.root / 'opt/piano').mkdir(parents=True, exist_ok=True)
        (t.root / 'opt/piano/prebuilt.sha256').write_text('2' * 64 + '  prebuilt-manifest.json\n')

        release = Release(t, version='1.2.0')
        mod = release.module()
        mod['offline_ready'] = lambda mode, **kw: True

        # Start Server: it must consume & delete auto-update.json immediately, skip welcome/wifi/confirm,
        # run update straight to done, and delete EFI/UniXNU/Cache but for uefi/ on completion!
        t.reset()
        shell = Shell(t)
        sent = []
        with mock.patch.object(tablet.macos_release, 'release', lambda: release.macos):
            server = setup.Server(
                sent.append,
                installer=lambda mode, **kw: tablet.TabletInstaller(mode, work=self.folder / f'auto-{len(sent)}', **kw),
                net='/nonexistent/piano-net',
                release=dict(version='1.2.0', macos=release.macos),
                installer_options=dict(shell=shell, fastboot=Fastboot(shell, tablet.CFG['disk']), assembly=mod),
                reboot=lambda a: None,
                mark=lambda: None,
            )
            server.online = lambda: False
            server.start()
            self.assertIsNotNone(server.worker)
            server.worker.join(10)

        screens = collapse([self.check(line)['screen'] for line in sent])
        self.assertEqual(screens, ['progress', 'done'])
        self.assertIn('CHECK note auto-update-other-build', server.log.text())
        self.assertFalse(auto_path.exists(), 'auto-update.json must be deleted on first consumption')
        kept = {'uefi/' + 'a' * 64} | {'uefi/' + sha(data) for data in MODULES}
        self.assertEqual({p.relative_to(cache).as_posix() for p in cache.rglob('*')}, {'uefi'} | kept,
                         'EFI/UniXNU/Cache must be deleted after update, but for the UEFI modules')

    def test_v100_legacy_shared_partition_direct_upgrade_to_v120_bridges_both_esp_and_shared(self):
        # Simulate a v1.0.0 installed tablet that carries legacy 4 GiB empty shared_data on GPT:
        # 1) Default confirm offer merges empty 4 GiB shared_data ('shared_data' in erase, keep=False);
        # 2) Toggling 'toggle_shared' flips keep=True ('shared_data' in keep) and preserves shared_data!
        t = self.installed('android-macos', sizes=dict(android=64, shared=4))
        self.assertIn('shared_data', t.parts)
        release = Release(t, version='1.2.0')
        server, sent = self.server(t, release=release)
        server.online = lambda: True
        self.act(server, dict(action='mode', value='update'))
        confirm = self.check(sent[-1])
        self.assertEqual(confirm['shared_choice']['keep'], False)
        self.assertIn('shared_data', confirm['erase'])
        self.act(server, dict(action='toggle_shared'))
        confirm_kept = self.check(sent[-1])
        self.assertEqual(confirm_kept['shared_choice']['keep'], True)
        self.assertIn('shared_data', confirm_kept['keep'])
        self.act(server, dict(action='confirm'))
        done = self.check(sent[-1])
        self.assertEqual(done['screen'], 'done')
        # Both hidden ESP EFI/UniXNU/Update and kept shared_data/piano-update bridge are populated!
        esp_files = t.files()
        shared_files = t.files('shared_data')
        self.assertIn('EFI/UniXNU/Update/state.json', esp_files)
        self.assertIn('piano-update/state.json', shared_files)

    def test_issue26_vab_updating_shows_slots_in_log_tail_and_one_tap_reboot_android_is_read_only(self):
        # 1) Untouched stock tablet RAM-booted with Virtual-A/B background merge (active=a, android=updating, vab=merging:src_b):
        #    shows tailored guidance without --set-active=b, prints SLOTS diagnostic line in log_tail, enables one-tap
        #    can_reboot_android=True, and reboot_android runs plain reboot with zero disk/SDAM changes!
        from tablet_files import slots_line
        t = self.tablet()
        t.slots = slots_line(t.triplet['vendor_boot_a'], active='a', android='updating', vab='merging:src_b', whole='a:0,b:0')
        reboots = []
        server, sent = self.server(t, reboot=reboots.append)
        server.online = lambda: True
        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='android-macos'),
                 dict(action='default_account'))
        t.changes = 0
        self.act(server, dict(action='confirm'))
        error = self.check(sent[-1])
        self.assertEqual((error['screen'], error['step'], error['can_reboot_android']), ('error', 'check', True))
        self.assertIn('重启到澎湃 OS', error['detail'])
        self.assertNotIn('--set-active=b', error['detail'])
        self.assertIn('vab=merging:src_b whole=a:0,b:0', error['log_tail'])
        self.assertEqual((t.changes, t.log), (0, []))
        self.act(server, dict(action='reboot_android'))
        self.assertEqual(reboots, ['reboot'])
        self.assertEqual((t.changes, t.log), (0, []))

        # 2) Installed dual-boot tablet tapping reboot_android arms once-android via bootflag.sh and reboots!
        t_inst = self.installed('android-macos')
        t_inst.power(18, False)
        reboots.clear()
        server2, sent2 = self.server(t_inst, reboot=reboots.append)
        t_inst.log.clear()
        t_inst.changes = 0
        self.act(server2, dict(action='reboot_android'))
        self.assertEqual(reboots, ['reboot'])
        self.assertEqual(t_inst.log, [('next-boot', 'android')])
        self.assertFalse(server2.probe.channel.writable)

        # 3) Pending OTA from slot A targeting slot B (active=b, vab=snapshotted:src_a): startup check fails read-only with
        #    SLOTS diagnostic in log_tail, explains fastboot --set-active=a && fastboot reboot, and suppresses reboot_android
        #    so user does not accidentally commit slot B!
        t_pend = self.tablet()
        t_pend.active_slot = 'b'
        t_pend.slots = slots_line(
            t_pend.triplet['vendor_boot_a'], active='b', android='updating', vab='snapshotted:src_a', whole='a:1,b:0'
        )
        server3, sent3 = self.server(t_pend, reboot=reboots.append)
        err3 = self.check(sent3[-1])
        self.assertEqual((err3['screen'], err3['step'], err3['can_reboot_android']), ('error', 'check', False))
        self.assertIn('fastboot --set-active=a && fastboot reboot', err3['detail'])
        self.assertIn('vab=snapshotted:src_a whole=a:1,b:0', err3['log_tail'])

        # 4) Untouched stock tablet already running on active slot B (active=b, android=b, vab=none, boot_b has Android):
        #    can_reboot_android=True so user can one-tap reboot back into HyperOS on slot B to flash full ROM locally!
        t_b = self.tablet()
        t_b.active_slot = 'b'
        (t_b.root / 'dev/disk/by-partlabel/boot_b').write_bytes(t_b.triplet['boot_a'])
        t_b.slots = slots_line(t_b.triplet['vendor_boot_a'], active='b', android='b', vab='none', whole='a:0,b:1')
        reboots.clear()
        server4, sent4 = self.server(t_b, reboot=reboots.append)
        err4 = self.check(sent4[-1])
        self.assertEqual((err4['screen'], err4['step'], err4['can_reboot_android']), ('error', 'check', True))
        t_b.changes = 0
        self.act(server4, dict(action='reboot_android'))
        self.assertEqual(reboots, ['reboot'])
        self.assertEqual((t_b.changes, t_b.log), (0, []))

    def test_reboot_android_arms_the_flag_unless_boot_a_is_whole_and_has_no_selector(self):
        for name, change, armed in (
                ('hooked', lambda data, stock: data, True),
                ('hooked, repacked without a valid AVB footer',
                 lambda data, stock: data.replace(b' |', b' |rooted ', 1)[:len(data) - 8] + data[-8:], True),
                ('stock boot flashed back', lambda data, stock: stock, False)):
            with self.subTest(name):
                t = self.installed('android-macos')
                boot = change(t.boot(), t.triplet['boot_a'])
                self.assertEqual(len(boot), len(t.boot()))
                (t.root / 'dev/disk/by-partlabel/boot_a').write_bytes(boot)
                reboots = []
                server, _ = self.server(t, reboot=reboots.append)
                self.assertTrue(server.can_reboot_android())
                t.log.clear()
                self.act(server, dict(action='reboot_android'))
                self.assertEqual((t.log, reboots), ([('next-boot', 'android')] if armed else [], ['reboot']))

    def test_slot_messages_name_the_reboot_button_only_when_it_is_shown(self):
        from tablet_files import slots_line
        both = {}
        for system in ('stock', 'no-kernel', 'macos', 'android-macos'):
            t = self.installed(system) if system.endswith('macos') else self.tablet()
            labels = t.root / 'dev/disk/by-partlabel'
            stock = t.triplet['boot_a']
            if system == 'no-kernel':
                (labels / 'boot_a').write_bytes((b'ANDROID!' + bytes(56) + b'piano.installer=1').ljust(len(stock), b'\0'))
            else:
                (labels / 'boot_b').write_bytes(stock)
            for active, android, vab in (
                    ('a', 'updating', 'merging:src_b'), ('a', 'updating', 'snapshotted:src_b'), ('a', 'updating', 'none'),
                    ('b', 'b', 'none'), ('b', 'unknown', 'none'), ('b', 'a', 'none'), ('b', 'a', 'cancelled:src_a'),
                    ('b', 'updating', 'merging:src_a'), ('b', 'unknown', 'merging:src_a'), ('b', 'updating', 'none'),
                    ('b', 'updating', 'snapshotted:src_a')):
                with self.subTest(system=system, active=active, android=android, vab=vab):
                    t.active_slot = active
                    t.slots = slots_line(t.triplet['vendor_boot_a'], active=active, android=android, vab=vab)
                    server, sent = self.server(t)
                    server.online = lambda: True
                    if active == 'a':
                        if system == 'no-kernel':   # another Android kernel is what makes the layout with Android a choice
                            (labels / 'boot_b').write_bytes(stock)
                        self.act(server, dict(action='mode', value='install'), dict(action='layout', id='android-macos'),
                                 dict(action='default_account'), dict(action='confirm'))
                    elif system == 'no-kernel':
                        (labels / 'boot_b').write_bytes((labels / 'boot_a').read_bytes())
                        server, sent = self.server(t)
                    error = self.check(sent[-1])
                    self.assertEqual((error['screen'], error['step']), ('error', 'check'))
                    zh, en = error['detail'].split(' / ')
                    shown = error['can_reboot_android']
                    self.assertEqual(('重启到澎湃 OS' in zh, 'Reboot to Android' in en), (shown, shown))
                    self.assertFalse('{' in error['detail'] or len(server.problem_detail) > setup.MAX_ERROR_DETAIL)
                    self.assertIn('nothing written', en)
                    if vab.startswith('merging') or (active, android, vab) == ('b', 'updating', 'none'):
                        self.assertNotIn('--set-active', error['detail'])
                    if active == 'b':
                        self.assertEqual(('位于 B 槽' in zh, 'is in slot B' in en), (android == 'b',) * 2)
                        self.assertEqual(('位于 A 槽' in zh, 'is in slot A' in en), (android == 'a',) * 2)
                    if active == 'b' and android in ('b', 'unknown') and vab == 'none':
                        self.assertIn('装一次官方更新，会换到 A 槽', zh)
                        self.assertTrue(en.endswith('macOS only: install script with --fix-slot-a.'), en)   # nothing is cut off
                    if not shown and '--set-active=a' not in zh.split('仅装')[0]:
                        way = ('官方完整包', 'stock full ROM') if (system, active) == ('macos', 'a') else \
                            (f'原厂 boot_{active}', f'stock boot_{active} image') if system == 'no-kernel' else \
                            ('按电源键开机', 'turn the tablet on')
                        self.assertTrue(way[0] in zh and way[1] in en, error['detail'])
                    both[system, active, android, vab] = shown
        self.assertEqual({key for key, shown in both.items() if shown}, {
            *(('stock', 'a', 'updating', vab) for vab in ('merging:src_b', 'snapshotted:src_b', 'none')),
            *(('android-macos', 'a', 'updating', vab) for vab in ('merging:src_b', 'snapshotted:src_b', 'none')),
            ('stock', 'b', 'b', 'none'), ('stock', 'b', 'unknown', 'none'), ('stock', 'b', 'updating', 'none'),
            ('stock', 'b', 'updating', 'merging:src_a'), ('stock', 'b', 'unknown', 'merging:src_a')})

    def test_a_layout_that_does_not_fit_the_disk_is_left_out_of_the_choice(self):
        t = self.tablet()
        server, _ = self.server(t)
        server.mode, server.probe = 'install', self.app(t, 'install', 'android-macos')
        server.probe.connect()
        self.addCleanup(server.probe.cleanup)
        real, small = setup.plan, 'android-windows-linux-macos'

        def plan(table, layout, sizes):
            if layout == small:
                raise ValueError('too little space')
            return real(table, layout, sizes)
        with mock.patch.object(setup, 'plan', plan):
            offered = [option['id'] for option in server.layouts()['options']]
        self.assertEqual(offered, [name for name in setup.LAYOUTS if name != small])
        with mock.patch.object(setup, 'plan', side_effect=ValueError('too little space')), self.assertRaisesRegex(ValueError, 'too little'):
            server.layouts()


if __name__ == '__main__':
    import unittest
    unittest.main()
