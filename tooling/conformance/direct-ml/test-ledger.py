# SPDX-License-Identifier: MIT
import unittest

from measure import attribute, ledger, verdict


def snapshot(pid, jobs, row=8, skipped=0):
    return ledger(f'''piano_gpu_frames 1 now_us=300 lost=0 skipped={skipped} rows_full=0
p row={row} pid={pid} role=app open=1 jobs={jobs} gpu_us=9 extra=3 name=local fixture
end rows=1 surfaces=0
''')


class Backend(unittest.TestCase):
    def test_no_completed_work(self):
        start = snapshot(42, 4)
        for after in [start, snapshot(13, 38)]:
            observation, _ = attribute(start, after, 42, 'gpu')
            self.assertEqual(verdict(dict(status='pass', observation=observation))['status'],
                             'backend_mismatch')
        self.assertEqual(attribute(start, snapshot(42, 5), 42, 'cpu')[0], 'backend_mismatch')

    def test_stale_or_disrupted(self):
        self.assertEqual(attribute(snapshot(42, 4), snapshot(42, 3), 42, 'gpu')[0], 'disrupted')
        self.assertEqual(attribute(snapshot(42, 4), snapshot(42, 6, skipped=1), 42, 'gpu')[0],
                         'disrupted')
        self.assertEqual(attribute(snapshot(42, 4), snapshot(42, 6), 42, 'gpu')[1]['jobs'], 2)
        with self.assertRaises(ValueError):
            ledger('piano_gpu_frames 1\np row=1 pid=2 jobs=5')


if __name__ == '__main__':
    unittest.main()
