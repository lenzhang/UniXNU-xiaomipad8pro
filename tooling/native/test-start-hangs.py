#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026-2027, Leo Zhang. All rights reserved.
"""start-hangs.py on made-up logs (the three hangs of W-569, good starts, replays) and on a tablet that stops answering."""
import importlib.util
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location('start_hangs', Path(__file__).with_name('start-hangs.py'))
sh = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sh)

ATTACH, CLASSES = b'PianoVideo: AVC-4K admission on', b'PianoVideoVT G1: sandbox grant x'
WATCH = b"waits: 60 s after launchd's start: 2 processes, longest wait for a kernel lock 58000 ms"


def boot(ident, *lines, args=b'piano-version=1.3.8-aa'):
    return [b'Darwin Kernel Version 27.3.0: Fri', b'zone_meta : ' + ident, b'Kernel boot args: ' + args, *lines]


def task(name):
    return b'launchd|2027-01-01 19:44:44.2 (' + name + b') <Notice>: Doing boot task'


class StartHangs(unittest.TestCase):
    def verdicts(self, lines):
        return [sh.verdict(s) for s in sh.merge(sh.starts(lines, 'log'))]

    def test_hangs_and_good_starts(self):
        good = [ATTACH, CLASSES, task(b'mount-phase-1'), task(b'data-protection')]
        self.assertEqual(self.verdicts(boot(b'0x1', *good)), [''])
        self.assertEqual(self.verdicts(boot(b'0x1', ATTACH, task(b'mount-phase-1'), task(b'later'))), ['attach'])
        self.assertEqual(self.verdicts(boot(b'0x1', task(b'early'), task(b'mount-phase-1'))), ['mount'])
        self.assertEqual(self.verdicts(boot(b'0x1', *good, WATCH)), ['watch'])
        self.assertEqual(self.verdicts(boot(b'0x1', *good, WATCH, args=b'piano-waits-watch=2')), [''])
        self.assertEqual(self.verdicts(boot(b'0x1', *good) + boot(b'0x2', ATTACH)), ['', 'attach'])

    def test_a_replay_counts_once_and_completes_the_start(self):
        cut = boot(b'0x1', ATTACH, task(b'mount-phase-1'))
        whole = boot(b'0x1', ATTACH, CLASSES, task(b'mount-phase-1'), task(b'later'))
        self.assertEqual(self.verdicts(cut + whole), [''])
        self.assertEqual(self.verdicts([b'Darwin Kernel Version 27.3.0: cut']), [])
        self.assertEqual([s['build'] for s in sh.merge(sh.starts(boot(b'0x1', args=b'') + whole, 'log'))], ['1.3.8-aa'])

    def restart(self, times, hang_at):
        state = {'boot': 0, 'now': 0.0, 'restarts': 0}

        def ask(command):
            if 'shutdown' in command:
                state['restarts'] += 1
                state['boot'] = None if state['restarts'] == hang_at else state['boot'] + 1
                return ''
            return '' if state['boot'] is None else f'boot {state["boot"]}'

        def sleep(seconds):
            state['now'] += seconds
        return sh.restart(times, '', 240, ask, sleep, lambda: state['now']), state['restarts']

    def test_restarts_stop_at_the_first_hang(self):
        self.assertEqual(self.restart(20, None), (0, 20))
        self.assertEqual(self.restart(20, 7), (1, 7))


if __name__ == '__main__':
    unittest.main()
