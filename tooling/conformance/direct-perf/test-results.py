#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Results with wrong answers, wrong metadata or without a cause for a number must not reach the table."""
import copy
import json
import math
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import pair
import results
from sources import Bad

HERE = Path(__file__).resolve().parent
MS = 1_000_000


def answer(what, kernel, words, **how):
    a = dict(what=what, kernel=kernel, words=words, **how)
    return dict(a, sha256=results.hashlib.sha256(results.struct.pack(f'<{words}I', *results.expected(a))).hexdigest())


def document(run='one', scale=1.0):
    """A workload document whose every time is known; scale stretches them."""
    first = lambda: [dict(spawned=100 * MS, entered=102 * MS, device=104 * MS, library=105 * MS, pipeline=107 * MS, committed=108 * MS,
                          answered=round((108 + 10 * scale) * MS), pid=9)]
    built = lambda us: {k: dict(specialize_us=[us * .2, us * .2], build_us=[us * .8, us * .8]) for k in ('compute', 'render')}
    per = dict(dispatches=2000, thread_us=[2.0 * scale] * 3, process_us=[3.0] * 3, gpu_us=[1.0] * 3)
    wait = dict(total_us=[20 * scale, 30 * scale, 40 * scale], record_us=[1] * 3, commit_us=[2] * 3, to_gpu_start_us=[3] * 3, gpu_us=[4] * 3, gpu_end_to_return_us=[5] * 3, process_cpu_us=9)
    # A long job of 10 ms every 10 ms from 1000 ms to 1100 ms. Short ones wait 4 ms; the last one comes after the long ones have ended.
    long = [[(990 + 10 * i) * MS, (1000 + 10 * i) * MS, (1010 + 10 * i) * MS, (1010 + 10 * i) * MS + 5] for i in range(10)]
    short = lambda at, waits: [at * MS, round((at + waits) * MS), round((at + waits + .16) * MS), round((at + waits + .2) * MS)]
    return dict(
        format='direct-perf-workload-1', run=run, pid=9, device='GPU', model='', os_build='26B1', boot='', started_ns=1, ended_ns=2,
        options=dict(rounds=0, long_ms=200, short_us=160, clients=1), clock_us=[[1000.0] * 8] * 6, order=['first', 'pipelines', 'record', 'wait', 'short'],
        before=dict(low_power=False, thermal=0, footprint=1, metal_allocated=1), after=dict(low_power=False, thermal=0, footprint=2**20, metal_allocated=2**20),
        sections=dict(first={k: first() for k in ('fill', 'built', 'new', 'seen')},
                      pipelines=dict(seed=5, cold=built(5000), hot=built(50), new_process=built(500)),
                      record=dict(dependent=copy.deepcopy(per), independent=copy.deepcopy(per), concurrent=copy.deepcopy(per)),
                      wait=dict(back_to_back=wait, each_refresh=copy.deepcopy(wait)),
                      short=dict(fields=['committed_ns', 'gpu_start_ns', 'gpu_end_ns', 'done_ns'], turns=10, wanted_us=160, alone=[short(500, .1), short(510, .1)],
                                 beside=[short(1001, 4 * scale), short(1021, 4 * scale), short(1200, .1)], long=[dict(pid=10, turns=99, in_flight=4, jobs=long)])),
        answers=[answer('clock', 'turns', 128, count=4096), answer('compute pipeline', 'seededKernel', 64, seed=5), answer('short job', 'turns', 64, count=10),
                 answer('record dependent', 'touch', 64, slots=1, dispatches=2000, rounds=25), answer('record independent', 'touch', 256 * 64, slots=256, dispatches=2000, rounds=25),
                 answer('record concurrent', 'touch', 128, slots=2000, dispatches=2000, rounds=25),
                 answer('wait back_to_back', 'touch', 64, slots=1, dispatches=1, rounds=3000), answer('wait each_refresh', 'touch', 64, slots=1, dispatches=1, rounds=300)])


def motionmark(scores=(1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000)):
    mean = math.exp(sum(map(math.log, scores)) / 8)
    tests = {t: dict(score=s) for t, s in zip(results.TESTS, scores)}
    return dict(version='1.3.1', options={'frame-rate': 120}, score=mean, scoreLowerBound=mean - 1, scoreUpperBound=mean + 1,
                results=[dict(score=mean, testsResults=dict(MotionMark=tests))])


def page(scene='scroll', **more):
    return dict(dict(format='direct-perf-page-1', run='r', scene=scene, seconds=2, viewport=[1600, 1000], pixel_ratio=2, wall_start_ms=1e12, wall_end_ms=1e12 + 2000,
                     hidden=0, changed=240, intervals_ms=[1000 / 120] * 240), **more)


class Files(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)

    def write(self, name, value):
        (self.dir / name).write_text(json.dumps(value))
        return self.dir / name

    def refused(self, why, fn, *args):
        with self.assertRaisesRegex(Bad, why):
            fn(*args)


class Workload(Files):
    def of(self, d):
        return results.workload(results.read(self.write('w.json', d), 'workload'))

    def test_known_times(self):
        m, notes = self.of(document())
        self.assertEqual(notes, [])
        self.assertEqual(m['first use built, from spawn']['samples'], [18.0])
        self.assertEqual(m['first use built, from main']['samples'], [16.0])
        self.assertAlmostEqual(m['pipeline render new_process']['samples'][0], 500)
        self.assertEqual(m['dispatch independent, this thread']['samples'], [2.0] * 3)

    def test_only_jobs_beside_long_compute_count(self):
        m, _ = self.of(document())
        self.assertEqual(m['short job beside, commit to GPU start']['samples'], [4.0, 4.0])     # not the third one, which had the GPU alone
        self.assertEqual(m['short job beside, commit to GPU start']['beside'], '2 of 3 beside a long job')
        d = document()
        d['sections']['short']['beside'] = d['sections']['short']['beside'][2:]
        self.assertIn('withheld', self.of(d)[0]['short job beside, commit to GPU start'])

    def test_wrong_answer(self):
        d = document()
        d['answers'][2]['sha256'] = '0' * 64
        self.refused('WRONG ANSWER: short job', self.of, d)

    def test_missing_answer(self):
        for what in ('clock', 'short job', 'record independent', 'compute pipeline'):
            d = document()
            d['answers'] = [a for a in d['answers'] if a['what'] != what]
            self.refused('no answer of', self.of, d)

    def test_metadata(self):
        for change, why in ((lambda d: d.pop('os_build'), 'os_build is missing'), (lambda d: d.update(os_build=''), 'empty'), (lambda d: d.update(pid=0), 'below'),
                            (lambda d: d.update(format='x'), 'instead of'), (lambda d: d.update(extra=1), 'unexpected extra'), (lambda d: d.update(clock_us=[[1.0] * 7] * 6), '7 entries'),
                            (lambda d: d['clock_us'].pop(), 'do not match'), (lambda d: d['sections']['record'].pop('independent'), 'independent is missing'),
                            (lambda d: d['sections']['record']['independent'].update(dispatches=10), 'reference shape')):
            d = document()
            d['clock_us'] = [list(c) for c in d['clock_us']]
            change(d)
            self.refused(why, self.of, d)

    def test_jobs_without_gpu_time(self):
        """A driver without a clock sample leaves both GPU times 0. That is not a job of no length."""
        d = document()
        d['sections']['short']['beside'][0][1:3] = [0, 0]
        d['sections']['record']['independent']['gpu_us'][0] = 0
        d['sections']['wait']['back_to_back']['to_gpu_start_us'][1] = -5e9
        m, _ = self.of(d)
        for name in ('short job beside, commit to GPU start', 'dispatch independent, GPU', 'submit and wait back_to_back, commit to GPU start'):
            self.assertIn('have no GPU time', m[name]['withheld'])
        for name in ('short job beside, commit to return', 'dispatch independent, this thread', 'submit and wait back_to_back, total', 'short job alone, commit to GPU start'):
            self.assertIn('samples', m[name])
        d = document()
        one = d['sections']['wait']['back_to_back']
        for key, samples in one.items():
            one[key] = samples if key == 'process_cpu_us' else [samples[0]] * 200
        one['gpu_us'][7] = 0
        got = self.of(d)[0]['submit and wait back_to_back, GPU']
        self.assertEqual((len(got['samples']), min(got['samples']), got['count']), (199, 4, '199 of 200 jobs with a GPU time'))

    def test_stamps_out_of_order(self):
        d = document()
        d['sections']['first']['seen'][0]['device'] = 1
        self.refused('out of order', self.of, d)

    def test_clock_control(self):
        d = document()
        d['clock_us'] = [[1000.0] * 8] * 4 + [[1050.0] * 8] * 2
        m, notes = self.of(d)
        self.assertTrue(m['submit and wait back_to_back, total']['clock_moved'])
        self.assertNotIn('clock_moved', m['short job alone, commit to return'])
        self.assertIn('wait: the clock check took 1000 us before and 1050 us after', notes)

    def test_other_job_size_is_said(self):
        d = document()
        d['sections']['short']['wanted_us'] = 300
        self.assertIn('160 us alone, 300 were wanted', self.of(d)[0]['short job alone, commit to return']['size'])


class Imports(Files):
    def test_motionmark(self):
        m, _ = results.motionmark(motionmark())
        self.assertAlmostEqual(m['MotionMark 1.3.1']['samples'][0], motionmark()['score'])
        for change, why in ((dict(version='1.3'), 'not 1.3.1'), (dict(score=9999), 'not the mean'), (dict(results=[]), 'no iteration')):
            self.refused(why, results.motionmark, dict(motionmark(), **change))
        d = motionmark()
        del d['results'][0]['testsResults']['MotionMark']['Suits']
        self.refused('7 of the 8', results.motionmark, d)
        d = motionmark()
        d['results'][0]['testsResults']['MotionMark']['Suits']['score'] = 9000
        self.refused('the tests give', results.motionmark, d)
        self.refused('no score', results.motionmark, dict(version='1.3.1', options={}, data=[]))        # the page's debug JSON

    def test_page(self):
        m, _ = results.page(page())
        self.assertAlmostEqual(m['page scroll, callbacks']['samples'][0], 120)
        for change, why in ((dict(hidden=1), 'hidden'), (dict(changed=100), 'only 100 of 240'), (dict(wall_end_ms=1e12 + 2300), 'wall clock'),
                            (dict(seconds=25), 'of 25 s'), (dict(intervals_ms=[-1.0] + [1000 / 120] * 240), 'backwards')):
            self.refused(why, results.page, page(**change))

    def test_video(self):
        v = dict(width=1920, height=1080, media_seconds=2.0, total=120, dropped=3, presented=117)
        self.assertEqual(results.page(page('video', video=v))[0]['video frames dropped']['samples'], [3])
        for change, why in ((dict(height=720), 'not 1920x1080'), (dict(total=60), 'not 60'), (dict(media_seconds=1.0, total=60), 'played in')):
            self.refused(why, results.page, page('video', video=dict(v, **change)))

    def test_ml_uses_the_runner(self):
        row = lambda backend, **more: json.dumps(dict(id='mlx-lm.decode', backend=backend, **more))
        for verdict, key in (('pass', 'samples'), ('below_target', 'samples'), ('mismatch', 'withheld'), ('skip', 'withheld')):
            (self.dir / 'results.jsonl').write_text(row('gpu', status='pass', timing=dict(rate=75.5)) + '\n' + row('pair', status=verdict))
            self.assertIn(key, results.ml(self.dir)[0]['mlx-lm.decode, generated tokens'])

    def test_driver_counters(self):
        line = 'direct_stats v=1 pid=7 proc=Maps group='
        text = '\n'.join((line + 'header dump=1', line + 'queue queue=0 records=5 dropped=0 total_us=10,20,30,40', line + 'end'))
        (self.dir / 'd.txt').write_text(text)
        m, notes = results.driver(self.dir / 'd.txt')
        self.assertEqual(m['driver Maps queue 0 total elapsed']['summary']['p50'], 10)
        self.assertIn('never added', notes[0])
        (self.dir / 'd.txt').write_text(text.rsplit('\n', 1)[0])
        m, notes = results.driver(self.dir / 'd.txt')
        self.assertEqual(m, {})
        self.assertIn('cut off', notes[1])

    def test_schema_keywords_are_not_skipped(self):
        self.refused('unknown keywords', results.validate, 1, dict(pattern='x'))
        self.refused('not of type', results.validate, True, dict(type='integer'))
        self.refused('not a finite', results.validate, float('nan'), dict(type='number'))
        for f in (HERE / 'schema').glob('*.json'):
            schema = json.loads(f.read_text())
            with self.assertRaises(Bad):
                results.validate({}, schema)


class Pair(Files):
    MACHINE = dict(tablet='a', os_build='26B1', panel_hz=120, pixels=[3200, 2136], brightness=.5, power='charger', low_power=False)

    def runs(self, change=lambda i, run, doc: None, count=3, faster=.5):
        """count runs a side, alternating; the change is `faster` times as long."""
        out = []
        for i in range(2 * count):
            side = 'change' if i % 2 else 'baseline'
            run = dict(format='direct-perf-run-1', id=f'{side[0]}{i}', side=side, started=1_798_000_000 + 600 * i, revision=dict(direct=f'{side}-d', kernel=f'{side}-k'),
                       machine=dict(self.MACHINE), parts=dict(workload=f'w{i}.json'))
            doc = document(f'w{i}', (faster if i % 2 else 1) * (1 + .001 * i))
            change(i, run, doc)
            self.write(f'w{i}.json', doc)
            out.append(self.write(f'run{i}.json', run))
        return out

    def test_table(self):
        table, notes, runs = pair.pair(self.runs())
        rows = {r['metric']: r for r in table}
        r = rows['submit and wait back_to_back, total']
        self.assertEqual(len(r['baseline']['runs']), 3)
        self.assertAlmostEqual(r['baseline']['median'], 30 * 1.002)
        self.assertAlmostEqual(r['baseline']['worst'], 40 * 1.004)
        self.assertEqual(r['difference'], 'better')
        self.assertAlmostEqual(r['percent'], -49.95, places=1)
        self.assertTrue(r['target']['met'])
        self.assertEqual(rows['dispatch concurrent, GPU']['difference'], 'inside the spread of the runs')
        self.assertIn('target without a measurement: MotionMark 1.3.1', notes)
        self.assertFalse(any('drift' in n for n in notes))
        self.assertIn('b0 short job beside, commit to return: 2 of 3 beside a long job', notes)
        text = pair.markdown(table, notes, runs)
        self.assertIn('| submit and wait back_to_back, total | us | 30.00 30.06 30.12 |', text)

    def test_few_runs_do_not_decide(self):
        rows = {r['metric']: r for r in pair.pair(self.runs(count=2))[0]}
        self.assertEqual(rows['submit and wait back_to_back, total']['difference'], 'fewer than three runs a side')

    def test_moved_clock_gives_no_difference(self):
        def warm(i, run, doc):
            if i == 3:
                doc['clock_us'] = [[1000.0] * 8] * 4 + [[1100.0] * 8] * 2
        r = {r['metric']: r for r in pair.pair(self.runs(warm))[0]}['submit and wait back_to_back, total']
        self.assertNotIn('percent', r)
        self.assertIn('the GPU clock moved', r['difference'])

    def test_blocks_are_said(self):
        def block(i, run, doc):
            run['started'] += 100_000 * (i % 2)
        self.assertTrue(any('drift' in n for n in pair.pair(self.runs(block))[1]))

    def test_unmatched_runs(self):
        def edit(which, fn):
            return lambda i, run, doc: fn(run, doc) if i in which else None
        for change, why in ((edit([1], lambda r, d: r['machine'].update(panel_hz=60)), 'machine differs'), (edit([1], lambda r, d: r['machine'].update(brightness=1)), 'machine differs'),
                            (edit([1], lambda r, d: d['options'].update(long_ms=5)), 'workload differs'), (edit([3], lambda r, d: r['revision'].update(kernel='another')), 'revision of the change differs'),
                            (edit([1, 3, 5], lambda r, d: r.update(revision=dict(direct='baseline-d', kernel='baseline-k'))), 'same revision'),
                            (edit([1], lambda r, d: d.update(run='w0')), 'same workload result'), (edit([1], lambda r, d: r.update(id='b0')), 'id twice'),
                            (edit([1], lambda r, d: d.update(os_build='26B2')), 'the workload ran on 26B2'), (edit([1], lambda r, d: r.pop('revision')), 'revision is missing'),
                            (edit([1, 3, 5], lambda r, d: r.update(side='baseline')), 'both sides'), (edit([1], lambda r, d: d['answers'][0].update(sha256='x')), 'WRONG ANSWER')):
            self.refused(why, pair.pair, self.runs(change))

    def test_missing_measurement_is_not_zero(self):
        def part(i, run, doc):
            if i == 1:
                doc['order'].remove('wait')
                doc['sections'].pop('wait')
                doc['clock_us'] = doc['clock_us'][1:]
                doc['order'] = list(doc['order'])
        self.refused('workload differs', pair.pair, self.runs(part))
        row = pair.compare('x', [results.metric('ms', 'less', [1.0])], [results.metric('ms', 'less', withheld='no clock')], [dict(metric='x', at_most=4)])
        self.assertEqual(row['change']['runs'], [None])
        self.assertIn('no clock', row['change']['withheld'])
        self.assertIsNone(row['target']['met'])
        self.assertNotIn('difference', row)

    def test_rates_have_their_tail_below(self):
        s = results.stats([1, 2, 3, 100], 'more')
        self.assertEqual((s['p95'], s['worst']), (1, 1))
        row = pair.compare('scroll latches', [results.metric('1/s', 'more', [x]) for x in (60, 61, 62)], [results.metric('1/s', 'more', [x]) for x in (80, 81, 82)], [dict(metric='scroll latches', at_least=115)])
        self.assertEqual((row['difference'], row['target']['met']), ('better', False))


class Programs(Files):
    def test_answers(self):
        out = self.dir / 'answers'
        subprocess.run(['c++', '-std=c++20', '-O1', '-Wall', str(HERE / 'host/answers.cpp'), '-o', str(out)], check=True)
        r = subprocess.run([str(out)], capture_output=True, text=True)
        self.assertEqual((r.returncode, r.stdout), (0, ''))

    @unittest.skipUnless(shutil.which('node'), 'no node')
    def test_page_script(self):
        """The page's own script on a clock of 120 Hz; what it saves must pass the importer, and a scene that stands still must not."""
        script = (HERE / 'page/scenes.html').read_text().split('<script>')[1].split('</script>')[0]
        for scene, still in (('scroll', False), ('drag', False), ('content', False), ('idle', False), ('video', False), ('scroll', True)):
            stub = STUB.replace('SCENE', scene).replace('STILL', json.dumps(still))
            r = subprocess.run(['node', '-e', stub + script + '\nsettle();'], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stderr)
            doc = json.loads(r.stdout)
            results.validate(doc, json.loads((HERE / 'schema/page.schema.json').read_text()))
            if still:
                self.refused('changed the picture', results.page, doc)
            else:
                self.assertAlmostEqual(results.page(doc)[0][f'page {scene}, callbacks']['samples'][0], 120, delta=.1)


STUB = """
let clock = 0, next = [], saved = null;
const video = { videoWidth: 1920, videoHeight: 1080, play: async () => {}, get currentTime() { return clock / 1000; }, requestVideoFrameCallback(f) { this.f = f; },
  getVideoPlaybackQuality: () => ({ totalVideoFrames: Math.round(clock * .06), droppedVideoFrames: 1 }), style: {} };
const context = { fillRect() {} };
const make = () => ({ style: {}, appendChild() {}, click() {}, getContext: () => context, scrollHeight: 128000, clientHeight: 1000, at: 0,
  get scrollTop() { return this.at; }, set scrollTop(v) { if (!STILL) this.at = v; } });
const items = { video };
globalThis.document = { getElementById: id => id in items ? items[id] : ['scroll', 'drag', 'content', 'text'].includes(id) ? items[id] = make() : null,
  createElement: make, addEventListener() {}, hidden: false };
globalThis.location = { search: '?scene=SCENE&seconds=3&run=r&video=x.mp4' };
Object.defineProperty(globalThis, 'navigator', { value: { userAgent: 'stub' } });
Object.assign(globalThis, { innerWidth: 1600, innerHeight: 1000, devicePixelRatio: 2, requestAnimationFrame: f => next.push(f) });
Object.defineProperty(globalThis, 'performance', { value: { now: () => clock + 1 } });
Date.now = () => 1.798e12 + clock + 1;
globalThis.Blob = class { constructor(parts) { saved = parts[0]; } };
URL.createObjectURL = () => 'blob:';
async function settle() {
  await new Promise(r => setImmediate(r));
  for (let i = 0; i < 2000 && !saved; i++) { clock += 1000 / 120; if (video.f && i % 2) { const f = video.f; f(0, { presentedFrames: i / 2 | 0 }); } const now = next; next = []; now.forEach(f => f(clock)); }
  console.log(saved);
}
"""

if __name__ == '__main__':
    unittest.main()
