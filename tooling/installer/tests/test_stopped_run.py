# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""A run the tablet does not survive leaves its log on the ESP, and the next start says so (W-503)."""
import json
import threading
import time
import unittest
from unittest import mock

from tablet_files import Release, tablet
from test_setup_server import Protocol
import feedback
import memory_check
import menu_config
import setup_server as setup

INSTALL = (dict(action='mode', value='install'), dict(action='layout', id='android-macos'), dict(action='default_account'))
OLD = ('00:01:00 STEP check\nLOCAL sync\n00:02:00 STEP partition\n00:03:00 STEP download\nLOCAL sync\n')


class StoppedRun(Protocol):
    def dies(self, t, status='clear', online=True):
        """An installation on T that the tablet dies in, as the assembly shows STATUS. Returns what the ESP holds then."""
        release, seen = Release(t), {}
        server, _ = self.server(t, release=release)
        server.online = lambda: online
        module = server.options['assembly']

        def assemble(**options):
            options['release'].status('scratch')
            options['release'].status(status, 5, 40, 'bytes')
            seen['log'] = t.files()[tablet.LOG].decode()
            seen['mounted'] = (t.root / 'run/setup-esp').is_symlink(), (t.root / 'run/record-esp').is_symlink()
            raise SystemExit('the tablet is gone')   # not an Exception: nothing after it runs, as in a panic
        module['assemble'] = assemble
        with mock.patch.object(threading, 'excepthook', lambda args: None):
            self.act(server, *INSTALL, dict(action='confirm'))
        server.over.set()
        self.assertEqual(t.files()[tablet.LOG].decode(), seen['log'])   # what is found after the restart
        return seen

    def test_the_log_on_the_esp_names_the_operation_before_it_begins(self):
        t = self.tablet()
        (t.root / 'proc/meminfo').write_text('MemTotal: 7600000 kB\nMemAvailable: 6100000 kB\nDirty: 12 kB\n')
        t.dmesg = '[  319.000000] sd 0:0:0:0: [sda] tag#7 timing out command, waited 30s\n[  319.1] Kernel command line: androidboot.serialno=fixture'
        seen = self.dies(t)
        block = seen['log'].rsplit(setup.RUNNING, 1)[1]
        self.assertIn('step=download status=clear done=5 total=40 mode=install version=0.2.0', block)
        self.assertIn('MemAvailable: 6100000 kB; Dirty: 12 kB', block)
        self.assertIn('battery=80 charging=False', block)
        self.assertIn('timing out command', block)
        self.assertEqual(seen['log'].count(setup.RUNNING), 1)
        self.assertEqual(seen['mounted'], (False, False))   # no mount is left in the transaction's way
        self.assertNotIn('fixture', seen['log'])   # the serial number

    def test_the_next_start_says_so_and_goes_on(self):
        t = self.tablet()
        self.dies(t)
        server, sent = self.server(t)
        server.online = lambda: True
        page = json.loads(sent[-1])
        self.check(sent[-1])
        self.assertEqual((page['screen'], page['stopped'], page['step']), ('error', True, 'download'))
        self.assertIn('Clearing and checking the space macOS', page['detail'])
        self.act(server, dict(action='back'))
        welcome = self.check(sent[-1])
        self.assertEqual((welcome['screen'], welcome['modes'][0]), ('welcome', 'install'))
        # Going on completes the installation; the old log stays in front, and the next start has nothing to say.
        self.act(server, *INSTALL, dict(action='confirm'))
        self.assertEqual(self.check(sent[-1])['screen'], 'done')
        log = t.files()[tablet.LOG].decode()
        self.assertIn('LAST SIGN OF LIFE: step=download status=clear', log)
        self.assertNotIn(setup.RUNNING, log)
        _, sent = self.server(t)
        self.assertEqual(self.check(sent[-1])['screen'], 'welcome')

    def test_an_installer_that_was_killed_says_so_as_it_starts_again(self):
        """GitHub issue #39: the page stayed at the memory test for good. Init starts it again, with the code it ended with."""
        t = self.tablet()
        self.dies(t, 'memory')
        t.dmesg = '[  509.2] Out of memory: Killed process 983 (python3)\n[  510.0] Kernel command line: androidboot.serialno=fixture'
        with mock.patch.object(tablet.TabletInstaller, 'last_log', lambda self: ''):   # it may not have got to the ESP
            server, sent = self.server(t, ended=137)
        page = self.check(sent[-1])
        self.assertEqual((page['screen'], page['stopped'], page['step']), ('error', True, 'download'))
        self.assertIn('安装器意外停止（代码 137），已经重新启动。最后在做：内存', page['detail'])
        self.assertIn('The installer stopped unexpectedly (code 137) and has started again. Last operation: This tablet returned', page['detail'])
        self.assertNotIn('lost power', page['detail'])
        self.assertNotIn('wrong data. ', page['detail'])
        self.assertFalse(memory_check.crashed)   # no sign of wrong data
        self.assertIn('Killed process 983', page['log_tail'])
        self.assertIn('LAST SIGN OF LIFE: step=download status=memory', server.log.text())
        server.online = lambda: True
        self.act(server, dict(action='back'))
        self.assertEqual(self.check(sent[-1])['screen'], 'welcome')
        self.act(server, *INSTALL, dict(action='confirm'))
        self.assertEqual(self.check(sent[-1])['screen'], 'done')
        self.assertIn('The installer ended with code 137', t.files()[tablet.LOG].decode())

    def test_an_installer_that_wrong_memory_ended_says_so_and_goes_on_slower(self):
        """GitHub issue #56. The codes as Linux has them: SIGBUS is another number on a Mac."""
        for code, name, asked, slower in ((132, 'SIGILL', 4761, 4224), (135, 'SIGBUS', 3187, 2092), (139, 'SIGSEGV', 2092, None)):
            with self.subTest(code=code):
                t = self.tablet()
                self.dies(t, 'memory')
                (t.root / 'order').touch()
                with mock.patch.multiple(memory_check, gear=asked, settled=0, crashed=False, doubtful=False, MARK=t.root / 'mem',
                                         SLOWER=t.root / 'order'):
                    server, sent = self.server(t, ended=code)
                    page = self.check(sent[-1])
                    zh, en = page['detail'].split(' / ')
                    self.assertEqual((page['screen'], page['stopped']), ('error', True))
                    self.assertIn(f'（代码 {code}），已经重新启动。多半是平板内存里的数据变错了。', zh)
                    self.assertIn(f"(code {code}) and has started again. Most likely this tablet's memory returned wrong data. ", en)
                    self.assertEqual(('内存已降低一档速度' in zh, 'one step slower' in en), (bool(slower),) * 2)
                    self.assertEqual(('不能再降速' in zh, 'cannot run any slower' in en), (not slower,) * 2)
                    self.assertTrue(en.endswith("Tap 'Continue' to go on."))
                    self.assertEqual((t.root / 'order').read_text(), str(slower or ''))
                    self.assertIn(f'code {code}, {name}', server.problem_detail)
                    self.assertIn(f'MEMORY the installer was ended by {name}', ' '.join(str(call) for call in print.mock_calls))   # into the log
                    server.online = lambda: True
                    seen, real = [], server.options['assembly']['assemble']

                    def assemble(**options):
                        seen.append((memory_check.doubtful, memory_check.gear))
                        server.record()
                        seen.append(t.files().get(tablet.GEAR))   # a restart of the tablet does not make it faster again
                        return real(**options)
                    server.options['assembly']['assemble'] = assemble
                    self.act(server, dict(action='back'), *INSTALL, dict(action='confirm'))
                    self.assertEqual(seen, [(True, slower or asked), f'{slower or asked}\n'.encode()])
                    done = self.check(sent[-1])
                    self.assertEqual((done['screen'], done['note']), ('done', 'memory'))
                    self.assertEqual(self.macos_words(t), [f'piano-ddr-max={slower or asked}'])

    def test_an_installer_that_ended_outside_a_run_shows_its_first_page_again(self):
        t = self.tablet()
        self.server(t)
        server, sent = self.server(t, ended=245)
        self.assertEqual(self.check(sent[-1])['screen'], 'welcome')
        self.assertIn('The installer ended with code 245', server.log.text())

    def test_what_a_killed_installer_left_mounted_is_taken_away(self):
        t = self.tablet()
        installer = tablet.TabletInstaller('install', shell=(shell := self.server(t)[0].options['shell']), work=self.folder / 'w')
        left, ran = ['/dev/loop1 /run/piano/scratch ext4 rw 0 0', '/dev/sda35 /run/setup-esp vfat rw 0 0'], []

        def run(command, **options):
            ran.append(command)
            if command.startswith('umount'):
                left[:] = [line for line in left if line.split()[1] != command.split()[1]]
            return 'MODEL=x\nMOUNTS\nproc /proc proc rw 0 0\n' + '\n'.join(left)
        with mock.patch.object(shell, 'run', run):
            installer.release_mounts(run('installer-device inspect'))
        self.assertEqual(ran[1:-1], ['umount /run/setup-esp', 'umount /run/piano/scratch'])

    def test_long_work_without_a_word_is_marked_and_a_hang_is_not(self):
        t = self.tablet()
        marks, seen = [], []
        server, _ = self.server(t, mark=lambda: marks.append(1))
        place = t.root / 'sys/block/loop3/stat'
        place.parent.mkdir(parents=True)
        steps = iter(((8, 0), (16, 0), (16, 99), (16, 200), (24, 1)))   # sectors done, what waits: a hang only waits longer

        def wait(_):
            seen.append(len(marks))
            if step := next(steps, None):
                place.write_text('  1 0 {0} 5 2 0 64 3 {1} {1} {1}\n'.format(*step))
            return not step
        marks.clear()
        with mock.patch.object(server, 'record'):
            server.keep_record(mock.Mock(wait=wait))
        self.assertEqual(seen, [0, 1, 2, 2, 2, 3])

    def test_a_failure_that_was_shown_is_not_a_dead_run(self):
        t = self.tablet()
        server, sent = self.server(t)
        server.online = lambda: True
        server.options['assembly']['assemble'] = mock.Mock(side_effect=OSError(5, 'Input/output error'))
        self.act(server, *INSTALL, dict(action='confirm'))
        self.assertEqual(self.check(sent[-1])['screen'], 'error')
        self.assertNotIn(setup.RUNNING, t.files()[tablet.LOG].decode())
        _, sent = self.server(t)
        self.assertEqual(self.check(sent[-1])['screen'], 'welcome')

    def test_the_log_of_a_version_before_this_one_tells_it_too(self):
        state = dict(mode='install')
        self.assertEqual(setup.stopped_run(OLD, state), ('download', None))
        self.assertIsNone(setup.stopped_run(OLD, {}))   # finished
        self.assertIsNone(setup.stopped_run(OLD + '00:04:00 ERROR Traceback\n', state))
        self.assertIsNone(setup.stopped_run(OLD + f'00:04:00 {setup.OTHER_NETWORK}\n', state))
        self.assertIsNone(setup.stopped_run('', state))
        self.assertEqual(setup.stopped_run(f'00:00:01 {setup.RUNNING} step=<x> status=bogus\n', {}), ('check', None))

    def test_the_report_holds_the_dead_run_and_its_console_and_waits_for_the_network(self):
        t = self.tablet()
        self.dies(t)
        pstore = t.root / 'sys/fs/pstore'
        pstore.mkdir(parents=True)
        (pstore / 'console-ramoops-0').write_text(
            '[    0.0] Kernel command line: piano.installer=1 androidboot.serialno=fixture\n[   99.0] Kernel panic - not syncing: made up\n')
        net = self.folder / 'piano-net'
        net.write_text('#!/bin/sh\ncase "$1" in\nscan) echo \'{"ssid":"home net","signal":3,"secure":true}\';;\n'
                       'status) echo \'{"state":"DISCONNECTED","ssid":"","ip":""}\';;\nesac\n')
        net.chmod(0o755)
        server, sent = self.server(t, net)
        self.assertEqual(json.loads(sent[-1])['feedback'], 'offline')
        reports = []
        with mock.patch.object(feedback, 'send', lambda url, meta, archive, **_: reports.append((meta, archive)) or True), \
                mock.patch.object(feedback, 'bundle', lambda log, meta, known: (meta, feedback.sanitize(log, known))):
            self.act(server, dict(action='feedback'))
            self.assertEqual(json.loads(sent[-1])['screen'], 'wifi')
            self.assertEqual(reports, [])
            self.act(server, dict(action='wifi_connect', ssid='home net', psk='right'))
            server.sender.join()
        (meta, log), = reports
        self.assertEqual(meta['failed_step'], 'download')
        self.assertIn('stopped without an error: download / clear', meta['crash_headlines'][0])
        self.assertIn('Kernel panic - not syncing: made up', log)
        self.assertIn('LAST SIGN OF LIFE: step=download status=clear', log)
        for secret in ('fixture', 'home net', 'command line'):
            self.assertNotIn(secret, log)
        page = json.loads(sent[-1])
        self.assertEqual((page['screen'], page['feedback'], page['stopped']), ('error', 'sent', True))
        self.act(server, dict(action='back'))
        self.assertEqual(self.check(sent[-1])['screen'], 'welcome')

    def run_with_memory(self, t, assemble=None, suspect=True):
        """An installation on T, in an environment that has just started, with wrong data when SUSPECT: then ASSEMBLE, or the real one. Every
        test finds wrong lines at the top gear only. Returns (the page at the end, the gear as macOS's system is assembled, what was printed)."""
        release, seen = Release(t), []
        print.reset_mock()   # tablet_files.Case has print
        with mock.patch.multiple(memory_check, gear=4761, settled=0, doubtful=False, MARK=t.root / 'mem', SLOWER=t.root / 'order',
                                 test=lambda: memory_check.gear == 4761):
            (t.root / 'order').touch()
            server, sent = self.server(t, release=release)
            server.online = lambda: True
            real = server.options['assembly']['assemble']

            def assembles(**options):
                seen.append(memory_check.gear)
                if suspect:
                    memory_check.suspect()
                return (assemble or real)(**options)
            server.options['assembly']['assemble'] = assembles
            with mock.patch.object(threading, 'excepthook', lambda args: None):
                self.act(server, dict(action='back'), *INSTALL, dict(action='confirm'))
            server.over.set()
        memory_check.waiting.clear()
        return json.loads(sent[-1])['screen'], *seen, '\n'.join(str(call.args[0]) for call in print.mock_calls if call.args)

    def macos_words(self, t):
        args = menu_config.parse(t.files()[tablet.MENU].decode())['macos']['args']
        return [word for word in args.split() if word.startswith('piano-ddr-')]

    def test_the_gear_of_a_run_that_was_not_finished_is_the_next_ones_and_macos_s(self):
        """W-540: the tablet dies, or the run ends with an error; the user starts again, and no data goes wrong this time."""
        for name, end in (('dies', SystemExit('the tablet is gone')), ('fails', OSError(5, 'Input/output error'))):
            with self.subTest(name):
                t = self.tablet()
                self.assertEqual(self.run_with_memory(t, mock.Mock(side_effect=end))[1], 4761)
                self.assertEqual(t.files()[tablet.GEAR], b'4224\n')
                screen, gear, log = self.run_with_memory(t, suspect=False)
                self.assertEqual((screen, gear), ('done', 4224))
                self.assertIn('unfinished run settled: 4224', log)
                self.assertEqual(self.macos_words(t), ['piano-ddr-max=4224'])
                self.assertNotIn(tablet.GEAR, t.files())   # the log is written once more after the end, the gear is not
                self.assertIn(tablet.LOG, t.files())

    def test_without_the_file_or_with_nonsense_in_it_the_run_is_as_ever(self):
        for text in (None, b'\xff\x00 no gear'):
            with self.subTest(text=text):
                t = self.tablet()
                self.run_with_memory(t, mock.Mock(side_effect=OSError(5, 'Input/output error')), suspect=False)
                self.assertNotIn(tablet.GEAR, t.files())
                if text:
                    (t.data('esp') / tablet.GEAR).write_bytes(text)
                screen, gear, log = self.run_with_memory(t, suspect=False)
                self.assertEqual((screen, gear, log.count('which is no gear of this DDR: ignored')), ('done', 4761, int(bool(text))))
                self.assertEqual(self.macos_words(t), [])
                self.assertNotIn(tablet.GEAR, t.files())

    def test_a_console_of_hyperos_is_not_taken(self):
        t = self.tablet()
        self.dies(t)
        pstore = t.root / 'sys/fs/pstore'
        pstore.mkdir(parents=True)
        (pstore / 'console-ramoops-0').write_text('Linux version 6.6 android\nprivate things\n')
        server, _ = self.server(t)
        self.assertNotIn('private things', server.log.text())
        self.assertIn('another system has started since', server.log.text())

    def test_the_log_is_written_again_while_one_operation_runs(self):
        t = self.tablet()
        server, _ = self.server(t)
        server.online = lambda: True
        waited = []

        def assemble(**options):
            options['release'].status('scratch')
            t.dmesg = '[  400.000000] ufshcd-qcom 1d84000.ufshc: made up'
            end = time.monotonic() + 10
            while 'made up' not in t.files()[tablet.LOG].decode() and time.monotonic() < end:
                time.sleep(0.01)
            waited.append('made up' in t.files()[tablet.LOG].decode())
            raise OSError(5, 'enough')
        server.options['assembly']['assemble'] = assemble
        with mock.patch.object(setup, 'RECORD_SECONDS', 0.05):
            self.act(server, *INSTALL, dict(action='confirm'))
        self.assertEqual(waited, [True])

    def test_a_record_that_cannot_be_written_stops_nothing(self):
        t = self.tablet()
        server, sent = self.server(t)
        server.online = lambda: True
        with mock.patch.object(tablet.TabletInstaller, 'record', side_effect=OSError(5, 'Input/output error')):
            self.act(server, *INSTALL, dict(action='confirm'))
        self.assertEqual(self.check(sent[-1])['screen'], 'done')

    def test_it_keeps_off_the_esp_where_it_could_be_in_the_way(self):
        t = self.tablet()
        installer = tablet.TabletInstaller('install', shell=(shell := self.server(t)[0].options['shell']), work=self.folder / 'w',
                                           fastboot=self.server(t)[0].options['fastboot'])
        with mock.patch.object(shell, 'run', side_effect=AssertionError('a command')):
            self.assertFalse(installer.record(b'x'))   # before the ESP is checked, or while the partition table may change
            installer.esp_checked = installer.record_alone = True
            installer.esp_mounts = 1
            self.assertFalse(installer.record(b'x'))   # mounted read-only: a second mount for writing is refused


for name in [name for name in vars(Protocol) if name.startswith('test_')]:
    setattr(StoppedRun, name, None)   # they run in their own file
del Protocol

if __name__ == '__main__':
    unittest.main()
