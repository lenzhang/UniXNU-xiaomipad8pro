#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The importer against captures whose truth is known. host/exports.cpp prints them with the kernel's own export code; each case below
then breaks one thing that broke, or could break, a published number."""
import base64
import json
import re
import struct
import subprocess
import tempfile
import unittest
from itertools import count
from pathlib import Path

import join
import pair
import replay
import results
from sources import Bad, clip_offset, load, merge_rings, parse_jobs, parse_ps, parse_ring

HERE = Path(__file__).resolve().parent
WALL, START = 1_798_000_000_000_000, 700_000_000                # the two clocks of host/exports.cpp
LEDGER, BUSY, TRACE = 'machdep.piano_gpu_frames', 'machdep.piano_gpu_busy', 'machdep.native_gop_flip_trace'


def setUpModule():
    global tmp, TEXT
    tmp = tempfile.TemporaryDirectory()
    program = Path(tmp.name) / 'exports'
    subprocess.run(['c++', '-std=c++20', '-O1', '-w', str(HERE / 'host/exports.cpp'), '-o', str(program)], check=True)
    TEXT = subprocess.run([str(program)], check=True, capture_output=True, text=True).stdout


def tearDownModule():
    tmp.cleanup()


def split(text):
    """[[name, wall us, rc, body]] of a capture; joined() writes it back."""
    out, at = [], 0
    for head in iter(lambda: re.compile(r'^@@ src (\S+) t=(\d+)\.(\d{6}) ms=0 rc=(\d+) bytes=(\d+)\n', re.M).search(text, at), None):
        at = head.end() + int(head[5])
        out.append([head[1], int(head[2] + head[3]), int(head[4]), text[head.end():at]])
    return out


def joined(reads):
    body = ''.join(f'@@ src {n} t={t // 10**6}.{t % 10**6:06d} ms=0 rc={rc} bytes={len(b)}\n{b}\n' for n, t, rc, b in reads)
    return f'@@ direct-perf 1 scene=weather t=0.0\n{body}@@ end t=9999999999.0\n'


def ring(first, total, now, flips, hz=0):
    head = struct.pack('<IIIIIIQQQII', 0x31524650, 1, 56, 32, 256, len(flips), first, total, now, 2340, hz)
    return base64.b64encode(head + b''.join(struct.pack('<QIIHHIII', us, frame, frame, 0, 0, 0, 0, 1) for us, frame in flips)).decode()


class Rows(unittest.TestCase):
    def row(self, text=None, **more):
        path = Path(tmp.name) / 'capture.txt'
        path.write_text(TEXT if text is None else text)
        self.capture = load(path)
        return join.row(self.capture, **more)

    def edited(self, name, change, which=None, **more):
        """The row after `change(body)` on the reads of one source (all, or those with the given places)."""
        reads = split(TEXT)
        mine = [r for r in reads if r[0] == name]
        for r in mine if which is None else [mine[i] for i in which]:
            r[3] = change(r[3])
        return self.row(joined(reads), **more)

    def near(self, got, want):
        self.assertIn('value', got)
        self.assertAlmostEqual(got['value'], want, delta=want * .001)
        self.assertLessEqual(got['low'], want * 1.0001)
        self.assertGreaterEqual(got['high'], want * .9999)

    def no_number(self, got, why):
        self.assertIn(why, got.get('withheld', got))
        self.assertNotIn('value', got)

    def test_the_known_scene(self):
        r = self.row()
        self.assertEqual(r['errors'], [])
        self.near(r['gpu']['all'], 5.2)
        self.near(r['gpu']['submits_per_latch'], 2.2)
        self.near(r['gpu']['clock']['cycles'], 5.72)            # 5.2 ms at 1100 MHz
        self.assertEqual(r['gpu']['all']['latches'], 180)       # the four latches outside the reads do not count
        s = r['service']
        self.assertEqual(s['attribution'], 'closed')
        self.near(s['processes']['Weather[500]'], 3.2)
        self.near(s['processes']['WindowServer[300]'], 2.0)
        self.assertAlmostEqual(s['residual_ms'], 0)
        app = r['pictures']['app']
        self.assertEqual((app['pictures'], app['read'], app['replaced'], app['pids']), (216, 180, 36, [500]))
        self.assertEqual(r['pictures']['latches_without_new_picture'], {'at_least': 0})
        self.near(r['cpu']['processes']['WindowServer[300]'], 10)
        self.near(r['cpu']['processes']['Weather[500]'], 5)

    def test_pointer_updates_are_not_latches(self):
        r = self.row()
        self.capture.marks = (START + 100_000, START + 2_900_000)
        r = join.row(self.capture)
        self.assertEqual(r['pointer']['pointer_only'], 168)
        self.assertEqual(r['pointer']['with_picture'], 168)
        self.assertEqual(r['display']['latches'], 168)

    def test_refreshes_come_from_time(self):
        d = self.row()['display']
        self.assertEqual(d['refreshes'], {2: 181})              # every picture stayed for two
        self.assertEqual(d['repeated'], 181)
        self.assertGreater(d['counter_disagrees'], 40)          # the frame counter says 1 and 3 there

    def test_missing_refreshes_are_counted(self):
        flips = [(START + round(i * 1e6 / 120), i) for i in range(100) if i not in (50, 51, 70)]
        reads = [['ring', WALL + START - 5000, 0, ring(0, 0, START - 4500, [])],
                 ['ring', WALL + START + 900_000, 0, ring(0, 97, START + 900_500, flips)]]
        d = self.row(joined(reads))['display']
        self.assertEqual((d['refreshes'], d['repeated'], d['same_refresh']), ({1: 94, 2: 1, 3: 1}, 3, 0))

    def test_truncated_file(self):
        self.no_number(self.row(TEXT[:len(TEXT) // 2])['display'], 'no covered flip interval')
        self.assertIn('no end line', self.capture.errors[0])

    def test_truncated_window(self):
        self.row()
        self.capture.marks = (START - 500_000, START + 1_000_000)
        r = join.row(self.capture)
        for part in ('display', 'gpu', 'service', 'cpu'):
            self.no_number(r[part], 'truncated: the flips do not cover the whole motion')

    def test_overwritten_flips(self):
        self.no_number(self.edited('ring', lambda b: ring(150, 184, START + 3_066_667, [(START + 3_000_000 + i, i) for i in range(34)]), [1])['display'],
                       'no covered flip interval')
        self.assertIn('flips were overwritten between two reads', self.capture.errors[0])

    def test_clock_mismatch(self):
        reads = split(TEXT)
        for r in reads[len(reads) // 2:]:
            r[1] += 40_000                                      # time of day was set in the middle
        self.no_number(self.row(joined(reads))['gpu'], 'no clock offset')
        self.assertIn('clock mismatch: no wall-to-ring offset fits', self.capture.errors[0])

    def test_declared_clock_error_is_clipped(self):
        self.row()
        c = self.capture
        reads, c.reads = c.reads, {'machdep.piano_gpu_state': c.reads['machdep.piano_gpu_state']}
        clip_offset(c, (WALL - 20_000, WALL + 180_000))
        self.assertLessEqual(c.offset[1], WALL + 3000)
        self.assertIn('ms into the future', c.clock_notes[0])
        c.reads = reads

    def test_wide_clock_gives_a_range(self):
        self.row()
        self.capture.flips = [f for f in self.capture.flips if f.us > START + 1_000_000]       # the motion began in the middle
        self.near(join.row(self.capture)['gpu']['all'], 5.2 * 180 / 121)
        self.capture.offset = (WALL - 150_000, WALL + 150_000)
        r = join.row(self.capture)['gpu']['all']
        self.no_number(r, 'the clock offset leaves the latch count uncertain')
        self.assertLess(r['range']['low'], r['range']['high'] * .95)

    def test_duplicate_flips(self):
        twice = [(START + 10_000, 1), (START + 10_000, 1), (START + 18_333, 2), (START + 26_667, 3)]
        reads = [['ring', WALL + START - 5000, 0, ring(0, 0, START - 4500, [])], ['ring', WALL + START + 40_000, 0, ring(0, 4, START + 40_500, twice)]]
        self.assertEqual(self.row(joined(reads))['display']['same_refresh'], 1)      # two latches in one refresh are shown as such
        with self.assertRaisesRegex(Bad, 'records and total disagree'):
            parse_ring(ring(0, 5, START + 40_500, twice))
        rings = [parse_ring(ring(0, 0, START, [])), parse_ring(ring(0, 4, START + 40_500, twice)), parse_ring(ring(0, 4, START + 50_500, twice))]
        self.assertEqual(len(merge_rings(rings)[0]), 4)         # the same records in two reads count once

    def test_duplicate_records(self):
        line = ('2026-12-26 11:41:20.000001+0800 localhost Maps[77:1a2b] [com.unixnu.piano.direct:submit] native-metal direct: render_cb=5 '
                'gpu_us=10 chunks=1 gpu_timed_chunks=1 gpu_submissions=1 kernel_submits=2 worker_cpu_us=3 worker_wall_us=4')
        self.assertEqual(len(parse_jobs(line, '+0800')), 1)
        with self.assertRaisesRegex(Bad, 'render_cb=5 of pid 77 twice'):
            parse_jobs(line + '\n' + line, '+0800')
        with self.assertRaisesRegex(Bad, 'a pid twice'):
            parse_ps('1 0 0:01.00 5 /a\n1 0 0:01.00 5 /a')

    def test_missing_app(self):
        r = self.row(app='Maps')
        self.no_number(r['pictures']['app'], 'missing app: no row of Maps')
        self.assertIn('unknown, not zero', r['cpu']['missing_app'])
        self.assertEqual(r['service']['attribution'], 'closed')     # the others stay attributed

    def test_partial_jobs(self):
        # Seven of 396 jobs lost their timestamps: below 99 %, so nobody gets a point.
        r = self.edited(LEDGER, lambda b: re.sub(r'(pid=500 .*? untimed=)0', r'\g<1>7', b), [-1])['service']
        self.no_number(r['attribution'], '% of the jobs have a time of their own')
        for p in r['processes'].values():
            self.assertTrue('at_least' in p and 'value' not in p)

    def test_lost_jobs_are_not_attributed(self):
        self.no_number(self.edited(LEDGER, lambda b: b.replace(' lost=0', ' lost=1'), [-1])['service']['attribution'], 'lost grew by 1')

    def test_residual(self):
        more = lambda us: lambda b: re.sub(r'busy_us (\d+)', lambda m: f'busy_us {int(m[1]) + us}', b)
        r = self.edited(BUSY, more(180 * 400), [-1])['service']                      # 0.40 ms per latch belong to nobody
        self.no_number(r['attribution'], 'busy - processes')
        self.assertAlmostEqual(r['residual_ms'], .4, places=3)
        self.assertEqual(self.edited(BUSY, more(180 * 250), [-1])['service']['attribution'], 'closed')
        r = self.edited(BUSY, more(-180 * 400), [-1])['service']                     # the processes have more than there was
        self.no_number(r['attribution'], 'busy - processes')
        self.assertLess(r['residual_ms'], 0)

    def test_reset(self):
        zero = lambda b: re.sub(r'busy_us \d+', 'busy_us 5', b)
        self.no_number(self.edited(BUSY, zero, [-1])['gpu'], 'a reset')
        # A reset in the middle after which the counter outgrew its first value: the ends alone look right.
        self.no_number(self.edited(BUSY, zero, [4])['gpu'], 'a reset')
        self.no_number(self.edited(LEDGER, lambda b: re.sub(r'(pid=500 .*? pictures=)\d+', r'\g<1>1', b), [-1])['service'], 'a reset')

    def test_window_server_restarted(self):
        self.no_number(self.edited(LEDGER, lambda b: b.replace('pid=300', 'pid=301'), [-1])['service'], 'WindowServer restarted')
        self.no_number(self.edited('ps', lambda b: b.replace('  300 ', '  301 '), [-1])['cpu'], 'restarted')

    def test_wrap(self):
        """The frame counter and the fences of the scene pass 2^32 (a wrong mask gives four thousand million)."""
        r = self.row()
        frames = [f.frame for f in self.capture.flips]
        self.assertTrue(frames[0] > 2**31 > frames[-1])
        stepped = [i % 7 == 3 for i in range(2, 184)]           # the wrap falls between two latches that agree
        self.assertEqual(r['display']['counter_disagrees'], sum(a != b for a, b in zip(stepped, stepped[1:])))
        self.assertEqual(r['service']['unfinished_at_marks'], [0, 0])

    def test_zero_work(self):
        still = lambda b: 'busy_us 7 low_busy_us 0 submits 7 bursts 1'
        self.no_number(self.edited(BUSY, still)['gpu'], 'did not move')
        first = split(TEXT)
        body = next(r[3] for r in first if r[0] == LEDGER)
        clock = count()
        same = lambda b: re.sub(r'now_us=(\d+)', lambda m: f'now_us={int(m[1]) + 333_333 * next(clock)}', body, count=1)
        self.no_number(self.edited(LEDGER, same)['service'], 'no job finished')

    def test_no_latch(self):
        now = lambda i: START + (24_333 if i == 0 else 3_066_667)
        reads = split(TEXT)
        for i, r in enumerate([r for r in reads if r[0] == 'ring']):
            r[3] = ring(0, 0, now(i), [])
        self.no_number(self.row(joined(reads))['gpu'], 'no latch between the two reads')

    def test_overlapping_rows(self):
        r = self.edited(LEDGER, lambda b: re.sub(r'(pid=500 .*? gpu_us=)(\d+)', lambda m: m[1] + str(int(m[2]) + 4_000_000), b), [-1])
        self.no_number(r['service'], 'overlapping rows')
        self.no_number(self.edited(BUSY, lambda b: re.sub(r'busy_us (\d+)', lambda m: f'busy_us {int(m[1]) + 4_000_000}', b), [-1])['gpu'], 'overlapping')

    def test_unlisted_surfaces(self):
        r = self.edited(LEDGER, lambda b: re.sub(r'(pid=500 .*? unlisted=)0', r'\g<1>3', b), [-1])['pictures']
        self.no_number(r['latches_without_new_picture'], '3 jobs did not list')

    def test_trace_hole(self):
        reads = split(TEXT)
        lines = [r for r in reads if r[0] == TRACE]
        for r in lines[1:-1]:
            reads.remove(r)
        r = self.row(joined(reads))
        self.assertTrue(any('presents were overwritten' in e for e in r['errors']))
        self.no_number(r['pointer'], 'flip trace')

    def test_failed_read(self):
        reads = split(TEXT)
        for r in reads:
            if r[0] == BUSY:
                r[2:] = [1, 'unknown oid']
        r = self.row(joined(reads))
        self.no_number(r['gpu'], 'the read failed')
        self.no_number(r['service'], 'no busy counter')

    def test_moving_clock(self):
        r = self.edited('machdep.piano_gpu_state', lambda b: b.replace('mhz=1100', 'mhz=500', 1), [4])['gpu']['clock']
        self.no_number(r['cycles'], 'the GPU clock moved')
        self.assertLess(r['cycles']['range']['low'], 5.72)


class IntoTheTable(unittest.TestCase):
    """A capture and the page's file of the same seconds, through a run's metadata, into named metrics."""
    def run_of(self, **page):
        folder = Path(tmp.name) / 'table'
        folder.mkdir(exist_ok=True)
        (folder / 'c.txt').write_text(TEXT.replace('scene=weather', 'scene=scroll', 1))
        start = (WALL + START) / 1000 + 500
        (folder / 'p.json').write_text(json.dumps(dict(dict(
            format='direct-perf-page-1', run='r', scene='scroll', seconds=2, viewport=[1, 1], pixel_ratio=2, wall_start_ms=start, wall_end_ms=start + 2000,
            hidden=0, changed=240, intervals_ms=[1000 / 120] * 240), **page)))
        (folder / 'run.json').write_text(json.dumps(dict(
            format='direct-perf-run-1', id='r', side='change', started=1_798_000_000, revision=dict(direct='1234567', kernel='1234567'),
            machine=dict(tablet='a', os_build='b', panel_hz=120, pixels=[1, 1], brightness=1, power='charger', low_power=False),
            parts=dict(captures=[dict(file='c.txt', page='p.json', app='Weather')]))))
        return pair.load_run(folder / 'run.json')

    def test_names_and_values(self):
        _, m, _ = self.run_of()
        for name, value in (('page scroll, callbacks', 120), ('scroll latches', 60), ('scroll GPU cycles per latch', 5.72), ('scroll Weather GPU per latch', 3.2),
                            ('scroll WindowServer GPU per latch', 2.0), ('scroll app pictures made', 72), ('scroll app pictures replaced unseen', 12)):
            self.assertAlmostEqual(m[name]['samples'][0], value, delta=value * .01, msg=name)
        self.assertEqual(m['scroll pointer-only updates']['samples'], [120])

    def test_page_outside_the_capture(self):
        start = (WALL + START) / 1000 + 2000
        _, m, _ = self.run_of(wall_start_ms=start, wall_end_ms=start + 2000)
        self.assertIn('truncated', m['scroll latches']['withheld'])

    def test_processes_of_one_name(self):
        point = lambda v: dict(value=v, low=v, high=v)
        self.assertEqual(results.by_name({'a[1]': point(1), 'a[2]': point(2)})['a']['value'], 3)
        self.assertEqual(results.by_name({'a[1]': dict(at_least=1), 'a[2]': dict(at_least=2)})['a'], {'at_least': 3})
        self.assertNotIn('value', results.by_name({'a[1]': point(1), 'a[2]': dict(at_most=2)})['a'])


class Published(unittest.TestCase):
    """The old arithmetic on the shape of its own input: a motion of 10 s, counters read a second before and after it."""
    def folder(self):
        folder = Path(tmp.name) / 'run' / 'weather'
        folder.mkdir(parents=True, exist_ok=True)
        flips = [[START + round(i * 1e6 / 60), 2 * i + (i % 9 == 4)] for i in range(600)]
        side = lambda s: {'epoch': (WALL + START) / 1e6 + s, BUSY: f'busy_us {10**6 + round((s + 2) * 300_000)} low_busy_us 0 submits {1000 + round((s + 2) * 180)} bursts 1',
                          'ps': f'300 1 0:{(s + 2) * .6:05.2f} 9 /x/WindowServer\n500 1 0:{(s + 2) * .3:05.2f} 9 /x/Weather'}
        (folder / 'control.json').write_text(json.dumps(dict(
            ring_complete=True, latches=600, flips=flips, start_us=START, end_us=START + 10_000_000, seconds=10.0, fps=60.0, gap_histogram_vsync={},
            counters_before=side(-1), counters_after=side(11), pad_epoch_start=(WALL + START) / 1e6, pad_epoch_end=(WALL + START) / 1e6 + 10, clock_error_us=2000)))
        polls = [(s + .5, 10**6 + round((s + 2.5) * 300_000), 1000 + round((s + 2.5) * 180)) for s in range(10)]
        (folder / 'poll.txt').write_text(''.join(
            f'G {(WALL + START) / 1e6 + s:.6f} at_us={START + round(s * 1e6) - 100} lvl=1 mhz=1100 x\nB {(WALL + START) / 1e6 + s:.6f} busy_us {b} low_busy_us 0 submits {n} bursts 1\n'
            for s, b, n in polls))
        return folder

    def test_old_normalization(self):
        """5 ms of GPU time per latch. The counters around the motion give 6 when divided by the motion's latches."""
        c = load(self.folder())
        self.assertEqual(c.errors, [])
        old, new = replay.old_row(c), join.row(c)
        self.assertAlmostEqual(old['outer_raw'], 6.0, places=2)
        self.assertAlmostEqual(new['gpu']['all']['value'], 5.0, delta=.02)
        self.assertAlmostEqual(old['ws_cpu'], 12.0, places=1)
        server = new['cpu']['processes']['WindowServer[300]']
        self.assertEqual(set(server) & {'value', 'at_most'}, {'at_most'})       # 10 is the truth; 12 is only its upper bound
        self.no_owner(new)

    def no_owner(self, row):
        self.assertNotIn('processes', {k for k in row['service'] if row['service'].get('attribution') == 'closed'})
        self.assertIn('withheld', row['pictures'])

    def test_rounding(self):
        self.assertTrue(replay.rounds_to(4.4349, '4.43'))
        self.assertFalse(replay.rounds_to(4.4362, '4.43'))
        self.assertTrue(replay.rounds_to(1571, '1571'))

    def test_split_table(self):
        split = json.loads(replay.PUBLISHED.read_text())['cpu_split']
        self.assertTrue(all(ok for *_, ok in replay.split_sums(split)))
        split['driver'][0] += .5
        self.assertFalse(all(ok for *_, ok in replay.split_sums(split)))

    def test_missing_run_is_an_error(self):
        with self.assertRaises(Bad):
            replay.replay(controls=tmp.name)


if __name__ == '__main__':
    unittest.main()
