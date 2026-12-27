# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest
from host import offline
from index import OFFLINE


class Contracts(unittest.TestCase):
    def test_model_only(self):
        rows = list(offline.outcomes())
        self.assertEqual([name for name, _, _ in rows], list(OFFLINE))
        self.assertEqual([result for _, result, _ in rows], ['offline-pass'] * 4)

    def test_handler_and_event(self):
        q = offline.Queue()
        job = q.submit('a', 0, signal=9)
        q.retire(job, 1, cause='timeout')
        self.assertRaises(ValueError, offline.check_endless, job, None)
        job.callbacks.reverse()
        self.assertRaises(ValueError, offline.check_endless, job, q.signals['a'])

    def test_collateral_failure_and_delay(self):
        q = offline.Queue()
        job, peer = q.submit('a', 0), q.submit('b', 0)
        q.retire(job, 1, cause='timeout')
        q.retire(peer, 1001)
        self.assertRaises(ValueError, offline.check_bystanders, job, [peer])
        peer.elapsed = 0
        peer.callbacks[-1] = 'error'
        self.assertRaises(ValueError, offline.check_bystanders, job, [peer])

    def test_unmapped(self):
        q = offline.Queue()
        job = q.submit('a', 0)
        q.retire(job, 0)
        self.assertRaises(ValueError, offline.check_wild, job, False)
        job.callbacks[-1] = 'error'
        self.assertRaises(ValueError, offline.check_wild, job, True)

    def test_feedback_and_next_commit(self):
        q = offline.Queue()
        job, after = q.submit('a', 0, metal4=True), q.submit('a', 1, metal4=True)
        q.retire(job, 1, cause='timeout')
        q.retire(after, 1, fill=7)
        self.assertRaises(ValueError, offline.check_feedback, job, after, 0)
        job.feedback *= 2
        self.assertRaises(ValueError, offline.check_feedback, job, after, 7)
        job.feedback.clear()
        self.assertRaises(ValueError, offline.check_feedback, job, after, 7)
