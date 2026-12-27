#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The recorder with scripted answers. Every record is synthetic: a pass here says nothing about a tablet."""
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / 'round_trip.py'
SCORER = HERE.parents[1] / 'tests/service_readiness.py'
START = ['yes'] * 6 + ['ok'] * 3
TRIP, AFTER = ['ok'] * 5, ['ok'] * 3
GOOD = START + TRIP * 3 + ['ok'] + AFTER * 3 + ['ok']


class Tests(unittest.TestCase):
    def trial(self, answers):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'record.json'
            result = subprocess.run([sys.executable, '-I', '-B', str(TOOL), 'run', str(path)], input='\n'.join(answers) + '\n',
                                    capture_output=True, text=True)
            self.assertEqual(result.stderr, '')
            record = json.loads(path.read_text())
            again = subprocess.run([sys.executable, '-I', '-B', str(TOOL), 'score', str(path)], capture_output=True, text=True)
        verdicts = dict(line.split(' ', 1) for line in again.stdout.splitlines())
        self.assertTrue(result.stdout.endswith(again.stdout))
        self.assertEqual(result.returncode, 0 if set(verdicts.values()) == {'PASS'} else 1)
        return record, verdicts, result.stdout

    def acc1(self, record):
        store = dict.fromkeys(('complete', 'enumerated', 'downloaded', 'opened', 'relaunched_after_restart'), True)
        whole = dict(record, approved_free_app=True, store=dict(store, elapsed_ms=1, error='none'))
        return subprocess.run([sys.executable, '-I', '-B', str(SCORER)], input=json.dumps(whole), capture_output=True, text=True).stdout.split('\n')

    def test_whole_round_trip(self):
        record, verdicts, _ = self.trial(GOOD)
        self.assertEqual(verdicts, dict(calendar='PASS', drive='PASS', photos='PASS'))
        self.assertEqual(self.acc1(record), ['PASS ACC1', ''])   # the Store job's row completes the record

    def test_push_connected_but_no_round_trip(self):
        # Ready before, and the change never reaches the tablet by itself: seen only after reopening (calendar), or not at all.
        late = ['ok', 'ok', 'ok', 'fail undelivered', 'ok']
        never = ['ok', 'ok', 'ok', 'fail undelivered', 'fail undelivered']
        record, verdicts, _ = self.trial(START + late + never + never + ['ok'] + AFTER * 3 + ['ok'])
        self.assertEqual(set(verdicts.values()), {'FAIL undelivered'})
        self.assertTrue(record['link_ok'])
        self.assertEqual((record['push']['received'], record['calendar']['return_read']), (False, True))
        self.assertEqual(self.acc1(record)[0], 'FAIL ACC1')

    def test_services_are_judged_apart(self):
        record, verdicts, out = self.trial(START + TRIP + ['ok', 'fail timeout'] + ['fail denied'] + ['ok'] + AFTER + ['ok'] * 2 + ['ok'])
        self.assertEqual(verdicts, dict(calendar='PASS', drive='FAIL timeout', photos='FAIL denied'))
        self.assertIn('Tablet, drive: delete the item', out)        # added, so it is cleaned up
        self.assertNotIn('Tablet, photos: delete the item', out)    # never added
        self.assertTrue(record['push']['received'])

    def test_lost_after_restart(self):
        answers = START + TRIP * 3 + ['ok'] + AFTER + ['fail mismatch', 'ok', 'ok'] + AFTER + ['ok']
        self.assertEqual(self.trial(answers)[1], dict(calendar='PASS', drive='FAIL mismatch', photos='PASS'))

    def test_stops(self):
        for word, flag in (('challenge', 'challenge_loop'), ('security', 'security_change')):
            for position in (6, 7, 12):
                record, verdicts, out = self.trial(GOOD[:position] + [f'stop {word}'] + ['ok'] * 40)
                self.assertEqual(set(verdicts.values()), {'STOP'})
                self.assertTrue(record[flag] and record['safety_stop'])
                self.assertTrue(out.split('Stopped.')[1])
                self.assertEqual(self.acc1(record)[0], 'STOP ACC1')

    def test_no_test_account_no_trial(self):
        for position in range(4):
            answers = ['yes'] * 6
            answers[position] = 'no'
            record, verdicts, out = self.trial(answers + ['ok'] * 40)
            self.assertEqual(set(verdicts.values()), {'OPEN'})
            self.assertNotIn('signs in', out)

    def test_failed_sign_in(self):
        record, verdicts, _ = self.trial(START[:6] + ['fail unavailable'])
        self.assertEqual((record['login']['error'], set(verdicts.values())), ('unavailable', {'OPEN'}))

    def test_ended_early_is_open(self):
        self.assertEqual(self.trial(GOOD[:18])[1], dict(calendar='OPEN', drive='OPEN', photos='OPEN'))

    def test_nothing_typed_is_kept(self):
        secret = 'someone@example.invalid'
        answers = [word for step in GOOD for word in (secret, f'ok {secret}', f'fail {secret}', '123456', step)]
        record, verdicts, out = self.trial(answers)
        self.assertEqual(set(verdicts.values()), {'PASS'})
        self.assertNotIn('example', json.dumps(record) + out)
        self.assertNotIn('123456', json.dumps(record) + out)
        for value in record.values():
            for leaf in value.values() if isinstance(value, dict) else [value]:
                self.assertTrue(type(leaf) in (bool, int) or leaf in ('none', 'ACC1'), leaf)

    def test_fixtures(self):
        with tempfile.TemporaryDirectory() as folder:
            made = []
            for name in 'ab':
                path = Path(folder) / name
                subprocess.run([sys.executable, '-I', '-B', str(TOOL), 'fixtures', str(path)], check=True)
                made.append({p.name: p.read_bytes() for p in path.iterdir()})
            size = subprocess.run(['sips', '-g', 'pixelWidth', '-g', 'pixelHeight', str(path / 'picture.png')], capture_output=True, text=True)
            self.assertIn('pixelWidth: 640', size.stdout)
        self.assertEqual(sorted(made[0]), ['event.ics', 'note-edited.txt', 'note.txt', 'picture.png'])
        self.assertNotEqual(made[0]['event.ics'], made[1]['event.ics'])   # two trials never meet the same event
        self.assertTrue(made[0]['event.ics'].endswith(b'END:VCALENDAR\r\n'))

    def test_partial_record_never_passes(self):
        verdict = runpy.run_path(str(TOOL))['verdict']
        for stage in (None, {}, dict(complete=True, error='none'), dict(complete=True, error='none', create=True, remote_read=True)):
            self.assertEqual(verdict(dict(drive=stage), 'drive'), 'OPEN')


if __name__ == '__main__':
    unittest.main()
