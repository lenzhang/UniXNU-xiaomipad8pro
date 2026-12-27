# SPDX-License-Identifier: BSD-2-Clause-Patent
import contextlib
import io
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest

import index
import ledger

NAMES = list(index.LIVE)
LISTING = ''.join(f'@@LIST {c.name} {c.seconds}\n' for c in index.LIVE.values())


def output(name, code='ok', detail=''):
    support = 'no' if code == 'unsupported' else 'unqueried'
    return (f'@@CASE {name}\n@@RESULT {name} status={code} ms=12 seconds={index.LIVE[name].seconds} '
            f'support={support} extra=ignored msg={json.dumps(detail)}\n').encode()


def store(path, value):
    path.write_text(json.dumps(value))


class Registration(unittest.TestCase):
    def test_exact(self):
        index.check(index.registrations())
        index.check_list(LISTING)
        self.assertEqual(len(index.INDEX), 236)
        self.assertEqual(len(NAMES), 232)
        self.assertEqual(sum(c.owner == 'core' for c in index.LIVE.values()), 81)

    def test_dropped_duplicate_reordered_wrong_limit(self):
        rows = list(index.registrations())
        for changed in (rows[1:], rows + rows[:1], rows[::-1], [(rows[0][0], 1, rows[0][2])] + rows[1:]):
            with self.assertRaises(ValueError):
                index.check(changed)
        for bad in (LISTING.split('\n', 1)[1], LISTING + '@@LIST fault.wild-pointer 60\n'):
            self.assertRaises(ValueError, index.check_list, bad)

    def test_no_live_body_or_bystander(self):
        source = '\n'.join(p.read_text() for p in (index.ROOT / 'cases').glob('*.mm'))
        for token in ('CASE("fault.', 'PARTNER(bystander)', 'endless()', '0x123456789000', 'while (atomic_load_explicit(&words[0]'):
            self.assertNotIn(token, source)
        self.assertEqual(source.count('PARTNER('), 2)


class Shard(unittest.TestCase):
    def test_dispositions(self):
        name = 'capability.dynamic-libraries'
        for code, (status, disposition) in ledger.STATUS.items():
            data = output(name, code, '' if code == 'ok' else 'reason\n@@RESULT spoof')
            rec = ledger.shard_result(name, data, {'rc': 0})
            self.assertEqual((rec['status'], rec['disposition']), (status, disposition))
            self.assertEqual(bool(ledger.stop_reason(rec)), disposition not in ledger.GOOD)
        self.assertEqual(ledger.shard_result(name, output(name, 'unsupported', 'NO'), {'rc': 0})['status'], 'skip')
        self.assertEqual(ledger.shard_result(name, output(name, 'unexpected-refusal', 'YES'), {'rc': 1})['status'], 'fail')

    def test_cannot_pass(self):
        name = NAMES[0]
        for data in (b'', output(name) * 2, output(name, detail='not supported'), output(name, 'unsupported'),
                     output(name)[:-2], output(NAMES[1]), output(name).replace(b'seconds=30', b'seconds=1')):
            self.assertEqual(ledger.shard_result(name, data, {'rc': 0})['disposition'], 'unavailable')
        for meta, want in (({'rc': 139}, 'crash'), ({'rc': 0, 'wd': 'stall'}, 'timeout'), ({'rc': 1}, 'unavailable')):
            self.assertEqual(ledger.shard_result(name, output(name), meta)['disposition'], want)
        contradicted = output(name, 'unsupported', 'error').replace(b'support=no', b'support=yes')
        self.assertEqual(ledger.shard_result(name, contradicted, {'rc': 0})['disposition'], 'unexpected-refusal')
        self.assertTrue(ledger.stop_reason(dict(disposition='success', gpu_events={'state.recovery': 1})))


class Import(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(dir=index.ROOT)
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.path = self.root / 'run'
        (self.path / 'list').mkdir(parents=True)
        (self.path / 'list/list.out').write_text(LISTING)
        (self.path / 'list-actual.txt').write_text('\n'.join(NAMES) + '\n')
        self.state = SimpleNamespace(dir=self.path, meta={}, done={})
        self.pair = {'D': 'fixture-D', 'K': 'fixture-K', 'extra': True}
        store(self.root / 'pair.json', self.pair)
        ledger.bind_run(self.state, self.root / 'bin', 'fixture', 'binary')
        self.selection(NAMES)

    def selection(self, names):
        ledger.select(self.state, NAMES, names)
        store(self.path / 'run.json', self.state.meta)

    def record(self, name, code='ok', detail=''):
        sid = f's{NAMES.index(name):05d}'
        base = self.path / 'shards' / sid
        base.mkdir(parents=True, exist_ok=True)
        meta = dict(shard=sid, cases=1, rc=0, gpu_events={})
        raw = output(name, code, detail)
        store(base / 'meta.json', meta)
        (base / (sid + '.out')).write_bytes(raw)
        rec = dict(ledger.shard_result(name, raw, meta), actual=name, case=name, shard=sid, gpu_events={})
        with (self.path / 'results.jsonl').open('a') as stream:
            print(json.dumps(rec), file=stream)
        self.state.done[name] = rec

    def test_complete_synthetic_distribution(self):
        for name in NAMES:
            if name == 'capability.mesh-shaders':
                self.record(name, 'unsupported', 'no mesh')
            else:
                self.record(name)
        rows, summary = ledger.assemble(self.path)
        self.assertEqual([r['case'] for r in rows], [c.name for c in index.INDEX])
        self.assertEqual(summary['distribution'], {'success': 231, 'expected-unsupported': 1, 'offline-pass': 4})
        self.assertFalse(summary['errors'] or summary['failures'])

    def test_partial_and_owner(self):
        self.record('pass.memoryless', 'fail', 'pixel 4 was red')
        rows, summary = ledger.assemble(self.path)
        self.assertEqual(summary['distribution']['unrun'], 231)
        self.assertEqual(next(f for f in summary['failures'] if f['case'] == 'pass.memoryless')['owner'], 'core')
        self.assertRaises(ValueError, ledger.bind_run, self.state, self.root / 'bin', 'fixture', 'binary')

    def test_exact_selection_and_resume(self):
        self.selection(NAMES[:1])
        self.record(NAMES[0])
        ledger.bind_run(self.state, self.root / 'bin', 'fixture', 'binary')
        self.selection(NAMES[1:2])
        self.assertEqual(self.state.meta['ordinary_ids'], NAMES[:2])
        self.assertRaises(ValueError, self.selection, list(index.OFFLINE))
        self.assertRaises(ValueError, self.selection, [])
        self.assertRaises(ValueError, ledger.bind_run, self.state, self.root / 'bin', 'fixture', 'other')

    def test_selected_ledger_and_missing_pair(self):
        self.selection(NAMES[:1])
        self.record(NAMES[0])
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(ledger.write(self.path), 0)
        results = (self.path / 'ledger.jsonl').read_text().splitlines()
        self.assertEqual(len(results), 236)
        summary = json.loads((self.path / 'ledger.json').read_text())
        self.assertEqual(summary['distribution'], {'success': 1, 'unrun': 231, 'offline-pass': 4})
        self.assertEqual(summary['pair'], {'D': 'fixture-D', 'K': 'fixture-K'})
        self.state.meta['pair']['K'] = None
        store(self.path / 'run.json', self.state.meta)
        self.assertIn('missing paired revision K', ledger.assemble(self.path)[1]['errors'])

    def test_empty_input(self):
        rows, summary = ledger.assemble(self.path)
        self.assertTrue(summary['errors'])
        self.assertEqual(summary['distribution'], {'unrun': 232, 'offline-pass': 4})
        self.assertEqual(len(rows), 236)

    def test_duplicate_result(self):
        self.record(NAMES[0])
        self.record(NAMES[0])
        rows, summary = ledger.assemble(self.path)
        self.assertEqual(rows[0]['disposition'], 'unavailable')
        self.assertTrue(summary['errors'])

    def test_stale_or_misclassified(self):
        self.record('capability.tile-pipelines', 'unsupported', 'no tile pipeline')
        p = self.path / 'results.jsonl'
        rec = json.loads(p.read_text())
        for field, value in (('owner', 'wrong'), ('status', 'pass'), ('disposition', 'success'), ('actual', 'fault.wild-pointer')):
            store(p, {**rec, field: value})
            rows, summary = ledger.assemble(self.path)
            self.assertTrue(summary['errors'])
            self.assertNotIn('success', summary['distribution'])

    def test_lost_shard(self):
        self.record(NAMES[0])
        (self.path / 'shards/s00000/s00000.out').unlink()
        rows, summary = ledger.assemble(self.path)
        self.assertEqual(rows[0]['disposition'], 'unavailable')
        self.assertTrue(summary['errors'])
