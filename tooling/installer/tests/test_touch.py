#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Keeping the touch program alive: what its controller's interrupts say, when it is started again and when it is left alone, and the log
that somebody can hand us."""
import io
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))
import stock_firmware  # noqa: E402
import tablet_log  # noqa: E402
import touch  # noqa: E402

FINGER = struct.pack('@llHHi', 0, 0, 3, 0x39, 7) + struct.pack('@llHHi', 0, 0, 0, 0, 0)
LIFT = struct.pack('@llHHi', 0, 0, 3, 0x39, -1) + struct.pack('@llHHi', 0, 0, 0, 0, 0)


class Shell:
    def __init__(self, root):
        self.root = Path(root)

    def path(self, name):
        return self.root / str(name).lstrip('/')


class Glass(unittest.TestCase):
    """A tablet of files: a controller (interrupts a second at each second), and a program that is scripted start by start."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.shell = Shell(folder.name)
        self.node = self.shell.path('/sys/class/misc/nvt-thp-spi9.0')
        for place in (self.node / 'device', self.shell.path('/proc'), self.shell.path('/run/piano'), self.shell.path('/dev/input')):
            place.mkdir(parents=True)
        (self.node / 'device/panel_vendor').write_text('csot\n')
        self.firmware = self.shell.path(touch.FIRMWARE.format('csot'))
        self.firmware.parent.mkdir(parents=True)
        self.firmware.write_bytes(b'x')
        self.said = io.StringIO()
        self.enterContext(mock.patch('sys.stdout', self.said))

    def interrupts(self, count):
        self.shell.path('/proc/interrupts').write_text(
            '           CPU0       CPU1\n'
            f' 40:       {count // 2}   {count - count // 2}   msmgpio 162 Edge      spi9.0\n'
            ' 41:       77777      0   msmgpio  99 Edge      spi9.1\n')

    def watch(self, seconds, *starts):
        """Supervise for SECONDS. STARTS, the last one again and again: (rate, {second: 'finger' | 'end'}, invalid frames a second), where RATE
        gives the interrupts of a second since that start. Returns [(the second of each start, how it ended)] and [(second, state)]."""
        clock = [0.0]
        total = [0]
        runs, states = [], []
        test = self

        class Run:
            def __init__(self, shell, node):
                self.rate, self.events, self.invalid = starts[min(len(runs), len(starts) - 1)]
                self.began = clock[0]
                runs.append([self.began, None])

            def at(self):
                return round(clock[0] - self.began)

            def ended(self):
                done = self.events.get(self.at()) == 'end'
                if done:
                    runs[-1][1] = 'ended'
                return 1 if done else None

            def fingers(self):
                return self.events.get(self.at()) == 'finger'

            def stop(self):
                runs[-1][1] = 'stopped'
                return None if self.invalid is None else int(self.invalid * self.at())

            def close(self):
                pass

        class Over(Exception):
            pass

        def sleep(pause):
            for _ in range(round(pause)):
                clock[0] += 1
                if runs[-1][1] is None:
                    at = clock[0] - runs[-1][0]
                    rate = starts[min(len(runs), len(starts)) - 1][0]
                    total[0] += int(rate(at) if callable(rate) else rate * at) - int(rate(at - 1) if callable(rate) else rate * (at - 1))
                test.interrupts(total[0])
                place = test.shell.path(touch.STATE)
                text = place.read_text().split()[0] if place.is_file() else '-'
                if not states or states[-1][1] != text:
                    states.append((clock[0], text))
                if clock[0] >= seconds:
                    raise Over

        self.interrupts(0)
        self.shell.path(touch.STATE).unlink(missing_ok=True)
        with self.assertRaises(Over):
            touch.supervise(self.shell, self.node, start=Run, clock=lambda: clock[0], sleep=sleep)
        return [tuple(run) for run in runs], states

    def test_a_controller_at_rest_and_in_use_is_left_alone(self):
        rest = 0.7   # a frame every 1.5 s
        for name, rate, events in (
                ('nobody touches it', rest, {}), ('always 120 frames a second', 120, {}), ('as fast, touched', 120, {300: 'finger'}),
                ('touched, then 120 a second with nothing on it', lambda at: rest * at if at < 100 else rest * 100 + 120 * (at - 100), {101: 'finger'})):
            with self.subTest(name):
                runs, states = self.watch(1200, (rate, events, 0))
                self.assertEqual((len(runs), [state for _, state in states][-1]), (1, 'ok'), (runs, states))

    def test_the_kernel_without_the_controllers_line_says_nothing(self):
        with mock.patch.object(touch, 'interrupts', lambda *args: None):
            runs, _ = self.watch(600, (0, {}, 0))
        self.assertEqual(len(runs), 1)

    def test_a_silent_controller_is_loaded_again_twice_and_then_the_page_says_so(self):
        runs, states = self.watch(1200, (0, {}, 0))
        self.assertEqual(len(runs), 1 + touch.RELOADS)
        self.assertEqual(states[-1][1], 'T4')
        self.assertLessEqual(states[-1][0], 70)
        runs, states = self.watch(600, (0, {}, 0), (0.7, {}, 0))   # the new start helps
        self.assertEqual((len(runs), states[-1][1]), (2, 'ok'))

    def test_a_controller_that_rests_without_a_frame_is_not_taken_for_silent_for_long(self):
        rests = lambda at: min(at, 12)   # noqa: E731   the frames of its start, then none
        runs, states = self.watch(1200, (rests, {}, 0))
        self.assertEqual(([start for start, _ in runs][:2], len(runs), {state for _, state in states[1:]}), ([0, 32], 3, {'ok'}), (runs, states))
        # One that sends nothing at all after a start is silent, whatever was learned before.
        runs, states = self.watch(1200, (rests, {}, 0), (rests, {}, 0), (0, {}, 0))
        self.assertEqual(states[-1][1], 'T4')

    def test_the_watchdogs_state_is_ended_within_seconds(self):
        stuck = lambda at: 0.7 * at if at < 40 else 28 + 150 * (at - 40)   # noqa: E731
        runs, states = self.watch(600, (stuck, {30: 'finger'}, 75), (0.7, {}, 0))
        self.assertEqual(len(runs), 2)
        self.assertLessEqual(runs[1][0], 47)
        self.assertEqual(states[-1][1], 'ok')

    def test_a_faster_controller_with_valid_frames_is_not_taken_for_stuck_again(self):
        fast = lambda at: 0.7 * at if at < 20 else 14 + 240 * (at - 20)   # noqa: E731
        runs, states = self.watch(1200, (fast, {20: 'finger'}, 0))
        self.assertEqual((len(runs), states[-1][1]), (2, 'ok'))
        self.assertIn('its frames were valid', self.said.getvalue())

    def test_a_finger_nobody_recognises(self):
        touched = lambda at: 0.7 * at if at < 15 else 10 + 120 * (at - 15)   # noqa: E731
        runs, states = self.watch(600, (touched, {}, 0))
        self.assertEqual((len(runs), states[-1][1]), (1 + touch.RELOADS, 'T5'))
        # A finger gives the two starts back.
        runs, states = self.watch(200, (touched, {}, 0), (touched, {}, 0), (0.7, {5: 'finger'}, 0))
        self.assertEqual((len(runs), states[-1][1]), (3, 'ok'))

    def test_a_program_that_ends_is_started_again_later_each_time(self):
        runs, states = self.watch(200, (0, {1: 'end'}, 0))
        began = [start for start, _ in runs]
        self.assertEqual([b - a - 1 for a, b in zip(began, began[1:])][:7], [1, 2, 4, 8, 15, 30, 30])
        self.assertEqual(states[-1][1], 'T3')
        self.assertLessEqual(states[-1][0], 12)
        # The display's start ends it once: back in a second, and no word on the page.
        runs, states = self.watch(200, (0.7, {3: 'end'}, 0), (0.7, {}, 0))
        self.assertEqual(([start for start, _ in runs], [state for _, state in states]), ([0, 4], ['-', 'ok']))

    def test_no_firmware_is_said_at_once(self):
        self.firmware.unlink()
        self.assertEqual(self.watch(10, (0, {1: 'end'}, 0))[1], [(1, '-'), (2, 'T2')])

    def test_no_controller(self):
        class Over(Exception):
            pass
        with mock.patch.object(touch, 'LocalSerial', lambda: self.shell), mock.patch.object(touch, 'PROBE_SECONDS', 0), \
                mock.patch.object(touch, 'controller', side_effect=[ValueError('No touch controller'), Over]), self.assertRaises(Over):
            touch.main()
        self.assertEqual(self.shell.path(touch.STATE).read_text(), 'T1 No touch controller\n')

    def test_a_real_program_its_input_device_and_its_end(self):
        program = self.shell.path('/live')
        program.write_text('#!/bin/sh\necho "$1 $2"\necho "THP stream opened; input=input7; awaiting baseline" >&2\n'
                           'trap \'echo "records=900 fingers=0 invalid=750 stale=0"; exit 0\' TERM\nwhile :; do sleep 0.05; done\n')
        program.chmod(0o755)
        self.shell.path('/sys/class/input/input7/event4').mkdir(parents=True)
        device = self.shell.path('/dev/input/event4')
        os.mkfifo(device)
        with mock.patch.object(touch, 'LIVE', str(program)):
            run = touch.Run(self.shell, self.node)
            until = time.monotonic() + 10
            while run.input is None and time.monotonic() < until:
                time.sleep(0.01)
            self.assertFalse(run.fingers())
            with device.open('wb', buffering=0) as events:
                events.write(LIFT)
                self.assertFalse(run.fingers())
                events.write(FINGER)
                self.assertTrue(run.fingers())
                self.assertFalse(run.fingers())
                self.assertIsNone(run.ended())
                self.assertEqual(run.stop(), 750)
            self.assertIsNotNone(run.ended())
        self.assertIn(f'{touch.CALIBRATION} /dev/nvt-thp-spi9.0', self.said.getvalue())


class Firmware(unittest.TestCase):
    def test_a_touch_firmware_missing_in_one_slot_is_taken_from_the_other(self):
        from importlib.machinery import SourceFileLoader
        from importlib.util import module_from_spec, spec_from_loader
        loader = SourceFileLoader('stage_firmware_other', str(HERE / 'stage-firmware'))
        tool = module_from_spec(spec_from_loader('stage_firmware_other', loader))
        loader.exec_module(tool)
        with tempfile.TemporaryDirectory() as folder:
            shell = Shell(folder)
            name = 'novatek_nt36532_piano_fw_csot.bin'
            for slot, held in (('a', ()), ('b', (name,))):
                place = shell.path(f'/mounted/odm_{slot}/firmware')
                place.mkdir(parents=True)
                for one in held:
                    (place / one).write_bytes(b'of slot b')
            reader = stock_firmware.Stock(shell)
            with mock.patch.object(stock_firmware.Stock, '_candidates', lambda self, partition: [(partition[:-1] + slot, None) for slot in 'ab']), \
                    mock.patch.object(stock_firmware.Stock, '_mount_one', lambda self, actual, runs, check_target=False:
                                      self.mounted.setdefault(actual, shell.path(f'/mounted/{actual}'))):
                missing = tool.stage(shell, reader)
            self.assertEqual((shell.path(tool.PLACE) / 'novatek/piano' / name).read_bytes(), b'of slot b')
            self.assertNotIn(f'odm_a:firmware/{name}', missing)
            self.assertIn('odm_a:firmware/novatek_nt36532_piano_fw_boe.bin', missing)


class Log(unittest.TestCase):
    SERIAL = 'fa6d2b91'

    def test_what_somebody_hands_us(self):
        with tempfile.TemporaryDirectory() as folder:
            shell = Shell(folder)
            for name, text in {
                    '/proc/uptime': '93.10 1.0\n', '/proc/interrupts': ' 40:  5  6  msmgpio 162 Edge  spi9.0\n 41:  1  0  gic  7 Level  ufshcd\n',
                    '/proc/bus/input/devices': 'I: Bus=0000\nN: Name="Piano THP Touchscreen"\nU: Uniq=\nN: Name="gpio-keys"\n',
                    '/proc/device-tree/serial-number': self.SERIAL + '\0', tablet_log.ABL: f'androidboot.serialno={self.SERIAL} x=1\n',
                    '/run/piano/touch.log': ''.join(f'[{i}] line {i}\n' for i in range(500)), '/run/piano/touch-state': 'T3 keeps ending\n',
                    '/run/piano/firmware.log': 'not on this tablet: odm_a:firmware/x.bin\n',
                    '/run/piano/setup.log': f'touch /dev/input/event4 0..31999 x 0..21359\nbtn /dev/input/event0\nTraceback of {self.SERIAL}\n',
                    tablet_log.LOG: f'12:00:00 ACTION mode\nusb {self.SERIAL} at 192.0.2.7\n'}.items():
                shell.path(name).parent.mkdir(parents=True, exist_ok=True)
                shell.path(name).write_text(text)
            kernel = '[1.0] nt36532e-thp spi9.0: THP firmware boot failed: -110\n[2.0] usb 1-1: SerialNumber: 55AA\n'
            with mock.patch.object(tablet_log, 'dmesg', lambda: kernel):
                text = tablet_log.report(shell.path)
            for part in ('TOUCH state: T3 keeps ending', '[0] line 0', '[499] line 499', 'odm_a:firmware/x.bin', 'msmgpio 162 Edge spi9.0',
                         'Piano THP Touchscreen, gpio-keys', 'touch /dev/input/event4 0..31999 x 0..21359; btn', 'THP firmware boot failed: -110',
                         'ACTION mode', 'usb <SERIAL> at <IP>', 'Traceback of <SERIAL>'):
                self.assertIn(part, text)
            for part in (self.SERIAL, '192.0.2', 'ufshcd', '55AA', 'line 250'):
                self.assertNotIn(part, text)

    def test_a_tablet_without_any_of_it(self):
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(tablet_log, 'dmesg', lambda: ''):
            self.assertIn('TOUCH state: (No such file or directory)', tablet_log.report(Shell(folder).path))

    def test_the_log_is_read_without_taking_the_tablet_over(self):
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / 'uptime').write_text('42.10 0.00\n')
            server = (HERE / 'server').read_text().replace('export PATH=/usr/sbin:/usr/bin:/bin ', 'export ').replace('/run/', f'{folder}/').replace(
                '</proc/uptime', f'<{folder}/uptime')
            host = Path(folder) / 'installer-host'

            def ask(text):
                return subprocess.run(['sh', '-c', server], input=text, text=True, capture_output=True, check=True).stdout.split('\n')
            self.assertEqual([line for line in ask('L5-1 echo hello; exit 3\nX5-2 echo no\n') if line], ['BEGIN L5-1', 'hello', 'END L5-1 3'])
            self.assertFalse(host.exists())
            self.assertEqual([line for line in ask('I5-1 echo hello\n') if line], ['BEGIN I5-1', 'hello', 'END I5-1 0'])
            self.assertTrue(host.exists())


if __name__ == '__main__':
    unittest.main()
