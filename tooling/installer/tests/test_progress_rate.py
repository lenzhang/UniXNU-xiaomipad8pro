#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_tablet.py (ProgressRate).
# Changed: this repository's module.
"""The download rate and remaining time the progress screen shows."""
from pathlib import Path
import sys
import types
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import progress as setup  # noqa: E402


class ProgressRate(unittest.TestCase):
    """The download rate and remaining time the progress screen shows."""

    TOTAL = 13 << 30

    def setUp(self):
        self.now, self.done = 1000.0, 0
        patch = mock.patch.object(setup, 'time', types.SimpleNamespace(monotonic=lambda: self.now))
        patch.start()
        self.addCleanup(patch.stop)
        self.progress = setup.Progress(setup.STEPS['install'], {})
        self.progress.activate('download')

    def receive(self, seconds, rate):
        for _ in range(seconds):
            self.now += 1
            self.done += int(rate)
            self.progress.update('download', self.done, self.TOTAL)

    def shown(self):
        message = self.progress.message()
        return next(s for s in message['steps'] if s['id'] == 'download')['rate_bps'], message['eta_s']

    def test_a_fast_window_after_a_slow_start_shows_the_fast_rate(self):
        self.receive(600, 25e3)
        self.receive(setup.RATE_WINDOW, 40e6)
        rate, eta = self.shown()
        self.assertEqual(rate, 40_000_000)
        later = sum(setup.NOMINAL_BYTES[n] / setup.nominal_rate(n) for n in ('assemble', 'boot'))
        self.assertAlmostEqual(eta, (self.TOTAL - self.done) / 40e6 + later, delta=1)

    def test_a_stall_longer_than_the_window_shows_zero_and_no_remaining_time(self):
        self.receive(30, 40e6)
        self.now += setup.RATE_WINDOW + 1
        self.assertEqual(self.shown(), (0, None))

    def test_no_byte_yet_shows_no_rate(self):
        self.now += 1
        self.assertEqual(self.shown(), (None, None))

    def test_a_local_step_between_its_coarse_stages_keeps_its_remaining_time(self):
        self.receive(30, 40e6)
        self.progress.activate('assemble')
        total = setup.NOMINAL_BYTES['assemble']
        self.now += 60
        self.progress.update('assemble', total // 8, total)
        self.now += 30
        eta = self.progress.message()['eta_s']
        later = setup.NOMINAL_BYTES['boot'] / setup.WRITE_RATE
        self.assertAlmostEqual(eta, (total - total // 8) / (total // 8 / 90) + later, delta=2)

    def test_local_step_first_update_at_same_timestamp_uses_nominal_rate(self):
        total = setup.NOMINAL_BYTES['assemble']
        # First update activates assemble at the same monotonic timestamp (elapsed == 0): must not divide by zero.
        self.progress.update('assemble', total // 8, total)
        eta = self.progress.message()['eta_s']
        want = (total - total // 8) / setup.ASSEMBLE_RATE + setup.NOMINAL_BYTES['boot'] / setup.WRITE_RATE
        self.assertEqual(eta, int(want))

    def test_per_step_estimates_elapsed_durations_and_active_step_eta(self):
        p = setup.Progress(setup.STEPS['install'], {}, 'install')
        p.activate('check')
        self.now += 7
        p.activate('partition')
        self.now += 19
        p.activate('download')
        self.done = 0
        for _ in range(10):
            self.now += 1
            self.done += int(40e6)
            p.update('download', self.done, self.TOTAL)
        msg = p.message()
        by_id = {s['id']: s for s in msg['steps']}
        self.assertEqual((by_id['check']['state'], by_id['check']['elapsed_s']), ('done', 7))
        self.assertEqual((by_id['partition']['state'], by_id['partition']['elapsed_s']), ('done', 19))
        self.assertEqual(by_id['download']['elapsed_s'], 10)
        self.assertAlmostEqual(by_id['download']['step_eta_s'], (self.TOTAL - self.done) / 40e6, delta=1)
        self.assertGreaterEqual(by_id['assemble']['est_s'], 600)
        self.assertEqual(by_id['boot']['est_s'], 5)

        # Sub-phased assemble step updates step_eta_s and freezes download's elapsed_s.
        p.status('decrypt', 1, 2, 'bytes')
        self.now += 45
        msg2 = p.message()
        by_id2 = {s['id']: s for s in msg2['steps']}
        self.assertEqual((by_id2['download']['state'], by_id2['download']['elapsed_s']), ('done', 10))
        self.assertEqual((by_id2['assemble']['state'], by_id2['assemble']['elapsed_s']), ('active', 45))
        self.assertLess(by_id2['assemble']['step_eta_s'], by_id2['assemble']['est_s'])


if __name__ == '__main__':
    unittest.main()
