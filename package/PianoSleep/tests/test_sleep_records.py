# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

from read_sleep_records import decode


class Records(unittest.TestCase):
    def test_terminal(self):
        line = 'kernel: piano-sleep: suspend 7: woke after 7200.009 s by rtc (scheduled wake maintenance); '
        r = decode(line + '0 polls, 8 IPIs, 2 spurious, more fields')
        self.assertEqual((r['attempt'], r['elapsed_ms'], r['reason']), (7, 7200009, 'rtc (scheduled wake maintenance)'))
        self.assertEqual((r['polls'], r['ipis'], r['spurious']), (0, 8, 2))
        r = decode(line.replace('rtc (scheduled wake maintenance)', 'interrupt 123') + '6 polls')
        self.assertEqual(r['reason'], 'interrupt 123')
        self.assertIsNone(r['ipis'])
        self.assertIsNone(r['spurious'])

    def test_cancel(self):
        prefix = 'piano-sleep: suspend 11 '
        self.assertIsNone(decode(prefix + 'cancelled by key: policy'))
        for phase in ('before', 'during'):
            r = decode(prefix + 'cancelled ' + phase + ' the park by cover (opened): nothing suspended')
            self.assertEqual(r['result'], 'cancelled')
            self.assertIsNone(r['elapsed_ms'])
        self.assertEqual(decode(prefix + 'aborted: CPUs 0x08 late')['result'], 'aborted')

    def test_snapshot(self):
        line = 'on; state 1, poll 100 ms, wake mask 0x17, max 0 s; suspends 8 (aborted 2), last 0 ms by cancelled, total 123 ms; wakes:'
        r = decode(line)
        self.assertEqual((r['result'], r['attempt'], r['reason']), ('snapshot', 8, 'cancelled'))
        self.assertIsNone(r['polls'])
        self.assertEqual((r['poll_ms'], r['mask'], r['elapsed_ms']), (100, 23, 0))
        self.assertIsNone(decode('unrelated display sleep'))
        self.assertEqual(decode('piano-sleep: suspend 8: woke after 0.100 s by usb; 1 polls')['elapsed_ms'], 100)


if __name__ == '__main__':
    unittest.main()
