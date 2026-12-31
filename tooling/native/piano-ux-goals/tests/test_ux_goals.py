#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of piano-ux-goals: uxtrace's arithmetic on recorded flip traces (W-203, 2026-12-31) and on made ones, and the script
against stubs. Usage: test_ux_goals.py [FOLDER-OF-BUILD.SH] [TEST...]
(run-tests.sh builds it once for all; without the folder, as scripts/ci/self-tests.py starts it, it is built here). No tablet, no window, no event."""
import atexit
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
if len(sys.argv) > 1 and Path(sys.argv[1]).is_dir():
    OUT = Path(sys.argv.pop(1)).resolve()
else:
    OUT = Path(tempfile.mkdtemp()).resolve()
    atexit.register(shutil.rmtree, OUT)
    subprocess.run(['bash', str(HERE.parent / 'build.sh'), str(OUT)], check=True, stdout=subprocess.DEVNULL)
UXT = str(OUT / 'uxtrace')


def rows(path):
    out = []
    for line in Path(path).read_text().splitlines():
        f = line.split()
        out.append(dict(seq=int(f[1]), t=float(f[2]), done=float(f[3]), latch=float(f[4]), frame=int(f[5]), swap=int(f[6]), pic=f[7] == f[8] == '1'))
    return out


class Trace:
    """A made trace: pictures at given times on a 120 Hz panel."""
    def __init__(self):
        self.lines, self.seq = [], 100

    def at(self, t, swap=True, base=1):
        self.lines.append(f'P {self.seq} {t:.3f} {t + .01:.3f} 5.000 {int(t / 8.3333)} {self.seq if swap else 0} {base} 1')
        self.seq += 1
        return self

    def run(self, a, b, step=8.3333):
        t = a
        while t < b:
            self.at(t)
            t += step
        return self


class Case(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir)

    def grade(self, args, trace, marks, extra=()):
        p, m = self.dir / 'p', self.dir / 'm'
        p.write_text(trace if isinstance(trace, str) else '\n'.join(trace.lines) + '\n')
        m.write_text('\n'.join(marks) + '\n')
        r = subprocess.run([UXT, 'grade', *map(str, args), str(p), str(m), *map(str, extra)], capture_output=True, text=True, check=True)
        self.assertEqual(r.stderr, '')
        return [(line.split()[0], line.split()[1], line) for line in r.stdout.splitlines()]

    def one(self, status, *a, **k):
        got = self.grade(*a, **k)
        self.assertEqual([x[1] for x in got], [status], got)
        return got[0][2]


class Recorded(Case):
    def check(self, name, hz, rate, pauses):
        path = HERE / 'fixtures' / name
        r = [x for x in rows(path) if x['pic']]
        a, b = r[0]['t'] - .0005, r[-1]['t']
        line = self.one('MISS', ['rate', 'drag', 115, 80, hz], path.read_text(), [f'M {a:.4f} begin drag', f'M {b:.4f} end drag'])
        d = [y['t'] - x['t'] for x, y in zip(r, r[1:])]
        self.assertIn(f'{len(d) * 1000 / sum(d):.1f} pictures/s', line)      # reckoned here a second time
        self.assertIn(f'longest gap {max(d):.0f} ms', line)
        self.assertIn(f'panel {hz} Hz', line)
        self.assertAlmostEqual(len(d) * 1000 / sum(d), rate, delta=1.5)
        self.assertEqual(sum(x >= 80 for x in d), pauses)
        self.assertEqual(f'{pauses} gaps' in line, pauses > 0)

    def test_every_second_refresh_at_144(self):
        self.check('drag-every-144.txt', 144, 71.8, 0)

    def test_pauses_at_120(self):
        r = [x for x in rows(HERE / 'fixtures/drag-every-120.txt') if x['pic']]
        d = [y['t'] - x['t'] for x, y in zip(r, r[1:])]
        self.check('drag-every-120.txt', 120, len(d) * 1000 / sum(d), sum(x >= 80 for x in d))
        self.assertGreater(sum(x >= 80 for x in d), 3)

    def test_readings_of_the_sysctl(self):
        text = (HERE / 'fixtures/readings.txt').read_text()
        out = self.dir / 'out'
        subprocess.run([UXT, 'import', str(HERE / 'fixtures/readings.txt'), str(out)], check=True)
        got = {x['seq']: x for x in rows(out)}
        want, heads = {}, 0
        for line in text.splitlines():
            if line.startswith('flip trace'):
                if (heads := heads + 1) == 2:
                    want = {max(want): want[max(want)]}
                continue
            f = dict(re.findall(r'(\w+)=(\S+)', line))
            ms, us = f['t'].split('.')
            seq = int(line[1:].split()[0])
            if heads > 1 and seq < min(want):
                continue        # the ring still has what was there before the start
            want[seq] = (int(ms) + int(us) % 1000 / 1000, int(f['frame']), int(f['swap']))
        self.assertEqual(set(got), set(want))
        self.assertTrue(all(abs(got[s]['t'] - w[0]) < .0011 and (got[s]['frame'], got[s]['swap']) == w[1:] for s, w in want.items()))
        # Its microseconds repeat the milliseconds' last digits: read plainly the order would be wrong.
        t = [got[s]['t'] for s in sorted(got)]
        self.assertEqual(t, sorted(t))


class Rate(Case):
    marks = ['M 1000 begin x', 'M 3000 end x']
    args = ['rate', 'x', 110, 50, 120]

    def test_full_rate(self):
        line = self.one('OK', self.args, Trace().run(990, 3010), self.marks)
        self.assertRegex(line, r'(119|120)\.\d pictures/s.*every refresh (99|100) %')

    def test_a_gap_is_a_miss_at_any_rate(self):
        t = Trace().run(990, 1900).run(1960, 3010)
        self.assertRegex(self.one('MISS', self.args, t, self.marks), r'longest gap (5\d|6\d) ms')

    def test_the_end_counts(self):
        self.assertIn('longest gap 3', self.one('MISS', self.args, Trace().run(990, 2650), self.marks))

    def test_a_late_start_counts(self):
        self.assertIn('longest gap 2', self.one('MISS', self.args, Trace().run(1200, 3010), self.marks))
        self.one('OK', self.args, Trace().run(1080, 3010), self.marks)

    def test_two_windows_leave_out_the_time_between(self):
        marks = ['M 1000 begin x', 'M 2000 end x', 'M 3000 begin x', 'M 4000 end x']
        self.one('OK', self.args, Trace().run(990, 2010).run(2990, 4010), marks)

    def test_missed_presents_are_void(self):
        t = Trace().run(990, 3010)
        del t.lines[100:103]
        self.assertIn('3 presents were missed', self.one('VOID', self.args, t, self.marks))
        self.one('OK', self.args, Trace().run(990, 3010).run(5000, 5100), self.marks)

    def test_refreshes_and_cursor_moves_are_no_pictures(self):
        t = Trace().run(990, 3010, 25)
        for i in range(200):
            t.at(3011 + i, swap=False).at(3011.5 + i, base=0)
        t.lines.sort(key=lambda x: float(x.split()[2]))
        t.lines = [re.sub(r'^P \d+', f'P {100 + i}', x) for i, x in enumerate(t.lines)]
        self.assertRegex(self.one('MISS', self.args, t, self.marks), r'(39|40)\.\d pictures/s')

    def test_void(self):
        still = Trace().at(900).at(3500)
        self.assertIn('stood still', self.one('VOID', self.args, still, self.marks))
        self.assertIn('did not arrive', self.one('VOID', self.args, Trace().run(990, 3010), self.marks + ['M 3100 moved x no']))
        self.assertIn('did not run', self.one('VOID', self.args, Trace().run(990, 3010), ['M 1 begin y']))
        self.assertIn('the app is open', self.one('VOID', self.args, Trace().run(990, 3010), ['V x the app is open']))
        self.assertIn('no flip trace', self.one('VOID', self.args, '', self.marks))
        self.assertIn('set to 60 Hz', self.one('VOID', ['rate', 'x', 110, 50, 60], Trace().run(990, 3010), self.marks))

    def test_a_blinking_cursor_is_no_movement(self):
        # TextEdit on the tablet, 2026-12-31: the cursor's picture every 92 ms, the first swipe shows after 236 ms.
        t = Trace()
        for at in range(700, 1200, 92):
            t.at(at)
        line = self.one('MISS', self.args, t.run(1236, 2010).run(2990, 4010), ['M 1000 begin x', 'M 2000 end x', 'M 3000 begin x', 'M 4000 end x'])
        self.assertRegex(line, r'longest gap 23\d ms .*0\.00 s into movement 1 of 2; first moved after \d ms \(median\), slowest 23\d ms in movement 1')

    def test_where_the_longest_gap_is(self):
        self.assertIn('the longest gap 0.90 s into movement 1 of 1', self.one('MISS', self.args, Trace().run(990, 1900).run(1960, 3010), self.marks))

    def test_a_frozen_list_that_did_scroll_is_a_miss(self):
        self.one('MISS', self.args, Trace().at(900).at(1050).at(2900), self.marks + ['M 3100 moved x yes'])


class Animation(Case):
    args = ['anim', 'x', 100, 50, 120]

    def test_from_the_first_picture_until_it_stands_still(self):
        t = Trace().at(500).run(1150, 1600).at(1750).at(2400)       # a clock tick after it is not part of it
        self.one('OK', self.args, t, ['M 1000 go x'])

    def test_a_stall_inside(self):
        t = Trace().run(1050, 1300).run(1700, 1900)
        self.assertRegex(self.one('MISS', self.args, t, ['M 1000 go x']), r'longest gap 40\d ms')

    def test_a_slide_show(self):
        self.one('MISS', self.args, Trace().run(1050, 2300, 100), ['M 1000 go x'])

    def test_nothing_moved(self):
        self.assertIn('1 of 2 movements', self.one('VOID', self.args, Trace().run(1050, 1500), ['M 1000 go x', 'M 5000 go x']))


class Delay(Case):
    def marks(self, n, seen=10, step=400):
        return [m for i in range(n) for m in (f'M {1000 + i * step} event x', f'M {1000 + i * step + seen} seen x')]

    def pictures(self, n, after=25, step=400):
        t = Trace()
        for i in range(n):
            t.at(1000 + i * step + after)
        return t

    def test_touch(self):
        args = ['delay', 'x', 40, 60]
        self.assertIn('median 25 ms (<= 40), p95 25', self.one('OK', args, self.pictures(30), self.marks(30), extra=['still']))
        self.one('MISS', args, self.pictures(30, 50), self.marks(30), extra=['still'])
        self.assertIn('20 needed', self.one('VOID', args, self.pictures(10), self.marks(10), extra=['still']))

    def test_p95_is_the_nearest_rank(self):
        t = Trace()
        for i in range(20):
            t.at(1000 + i * 400 + (25 if i < 18 else 90 + i))
        self.assertIn('p95 108 ms', self.one('MISS', ['delay', 'x', 40, 60], t, self.marks(20), extra=['still']))

    def test_the_picture_before_the_answer_does_not_count(self):
        t = Trace()
        for i in range(5):
            t.at(1002 + i * 400).at(1000 + i * 400 + 80)
        self.assertIn('median 80 ms', self.one('OK', ['delay', 'x', 100, 0], t, self.marks(5)))

    def test_a_moving_screen_is_void(self):
        self.assertIn('30 on a moving screen', self.one('VOID', ['delay', 'x', 40, 60], Trace().run(500, 14000), self.marks(30), extra=['still']))

    def test_no_answer_is_void(self):
        marks = [m for m in self.marks(30) if 'event' in m]
        self.assertIn('30 without an answer', self.one('VOID', ['delay', 'x', 40, 60], self.pictures(30), marks))

    def test_one_unlock(self):
        self.one('OK', ['delay', 'x', 500, 0], self.pictures(1, 300), self.marks(1, 200), extra=['once'])
        self.one('VOID', ['delay', 'x', 500, 0], self.pictures(1, 300), self.marks(1, 200))


class Wake(Case):
    def test_picture_and_light(self):
        marks = ['M 1000 event wake power-key', 'M 1300 lit wake', 'M 9000 event wake power-key', 'M 9200 lit wake']
        line = self.one('OK', ['wake', 'wake', 500], Trace().at(1250, swap=False).at(9450), marks)
        self.assertIn('slowest 450 ms', line)
        self.one('MISS', ['wake', 'wake', 400], Trace().at(1250, swap=False).at(9450), marks)
        self.assertIn('1 of 2 wakes', self.one('VOID', ['wake', 'wake', 500], Trace().at(1250).at(9450), marks[:3]))


class App(Case):
    marks = ['M 1000 open a', 'M 1100 pid a', 'M 2400 seen a', 'M 2600 input a', 'M 9000 open a', 'M 9050 pid a', 'M 9400 seen a']

    def test_two_starts(self):
        t = Trace().at(1500).at(2420).at(9100).at(9430)
        line = self.one('OK', ['app', 'a', .6, 1.5], t, self.marks)
        self.assertIn('0.43 s (<= 0.6)', line)
        self.assertIn('the start before it 1.42 s (no target)', line)
        got = self.grade(['app', 'a', .4, 1.4], t, self.marks, extra=['boot'])
        self.assertEqual([x[:2] for x in got], [('a-first', 'MISS'), ('a', 'MISS')])
        self.assertIn('answers input 1.60 s', got[0][2])

    def test_void(self):
        t = Trace().at(1500).at(2420)
        self.assertIn('no window or no picture', self.one('VOID', ['app', 'a', .6, 1.5], t, self.marks))
        self.assertIn('not started twice', self.one('VOID', ['app', 'a', .6, 1.5], t, self.marks[:4]))
        self.assertIn('is open', self.one('VOID', ['app', 'a', .6, 1.5], t, ['V a the app is open with unsaved work']))

    def test_notes_and_cost(self):
        marks = [*self.marks, 'M 9401 cost a the app used 0.30 s of processor time', 'M 900 note a it was open and was quit for this', 'M 1 note b another']
        line = self.one('OK', ['app', 'a', .6, 1.5], Trace().at(1500).at(2420).at(9100).at(9430), marks)
        self.assertIn('the app used 0.30 s of processor time;', line)
        self.assertTrue(line.endswith('; it was open and was quit for this'), line)


class Cpu(Case):
    def test_between_two_readings(self):
        # A recorded reading, and the same after 2 s: cpu6-7 half of it at its lowest level and half at its highest.
        text = (HERE / '../../piano-top/tests/fixtures/cpufreq-sample1.txt').read_text()
        lists = re.findall(r'res_ms=(\S+)', text)
        self.assertEqual(len(lists), 2)
        levels = [[x.split(':') for x in one.split(',')] for one in lists]
        levels[1][0][1] = str(int(levels[1][0][1]) + 1000)
        levels[1][-1][1] = str(int(levels[1][-1][1]) + 1000)
        levels[0][3][1] = str(int(levels[0][3][1]) + 2000)
        later = text
        for old, new in zip(lists, levels):
            later = later.replace(old, ','.join(':'.join(x) for x in new))
        later = re.sub(r' launch_boost_ms=(\d+)', lambda m: f' launch_boost_ms={int(m[1]) + 1500}', later)
        for name, body in (('a', text), ('b', later)):
            (self.dir / name).write_text(body)
        r = subprocess.run([UXT, 'cpu', 'cpu:x', str(self.dir / 'a'), str(self.dir / 'b')], capture_output=True, text=True, check=True)
        self.assertRegex(r.stdout, r'^cpu:x +INFO ')
        self.assertIn(f'cpu0-5 mean {levels[0][3][0]} of {levels[0][-1][0]} MHz', r.stdout)
        self.assertIn(f'cpu6-7 mean {(int(levels[1][0][0]) + int(levels[1][-1][0])) / 2:.0f} of {levels[1][-1][0]} MHz', r.stdout)
        self.assertIn('raised for app starts 1.5 s, for input 0.0 s', r.stdout)
        self.assertNotIn('nan', r.stdout)
        r = subprocess.run([UXT, 'cpu', 'cpu:x', str(self.dir / 'none'), str(self.dir / 'b')], capture_output=True, text=True, check=True)
        self.assertIn('no machdep.piano_cpufreq_state', r.stdout)


class Script(Case):
    """piano-ux-goals.sh itself: the tablet's commands and both halves are stubs, the grading is real."""
    ACT = r'''#!/usr/bin/env python3
import os, signal, sys, time
now = lambda: time.clock_gettime(time.CLOCK_UPTIME_RAW) * 1000
def m(*a): print('M %.3f' % now(), *a, flush=True)
op = sys.argv[1]
if op == 'check': print('check post=1 ax=1 locked=%s hz=120' % os.environ.get('T_LOCKED', '0')); sys.exit()
open(os.environ['T_DIR'] + '/started', 'a').write(op + '\n')
if os.environ.get('T_HANG'):
    def end(*_): open(os.environ['T_DIR'] + '/told', 'w').close(); sys.exit(143)
    signal.signal(signal.SIGTERM, end); time.sleep(60)
if op == 'apps':
    if os.environ.get('T_OPEN'): print('R /Some Where/System Settings.app', flush=True); m('note', 'app:settings', 'it was open and was quit for this')
    for a in sys.argv[2:]:
        l = a.split('=')[0]
        for i in range(2): m('open', l); m('pid', l); m('seen', l); time.sleep(.03)
if op == 'scroll': m('begin', sys.argv[2]); time.sleep(.5); m('end', sys.argv[2]); m('moved', sys.argv[2], 'yes')
if op == 'animations': m('go', 'anim:minimise'); time.sleep(.6)
if op == 'menus':
    for i in range(5): m('event', 'menu:bar'); m('seen', 'menu:bar'); time.sleep(.05)
if op == 'pointer':
    for i in range(24): m('event', 'touch'); m('seen', 'touch'); time.sleep(.05)
'''
    # `record` makes 120 pictures a second; everything else is the built program.
    UXT = r'''#!/usr/bin/env python3
import os, signal, sys, time
if sys.argv[1] != 'record':
    if sys.argv[1] == 'wake': print('V wake a stub', flush=True); sys.exit()
    os.execv(os.environ['T_UXT'], ['uxtrace'] + sys.argv[1:])
now = lambda: time.clock_gettime(time.CLOCK_UPTIME_RAW) * 1000
a = now() - 10000      # the drag stub does not take its ten seconds
stop = []
signal.signal(signal.SIGTERM, lambda *_: stop.append(1))
open(sys.argv[2] + '.ready', 'w').close()
while not stop: time.sleep(.01)
if os.environ.get('T_NOTRACE'): sys.exit(1)
f = open(sys.argv[2], 'w'); i = 0
while a + i * 8.3333 < now(): print('P', i, '%.3f 0 5 %d %d 1 1' % (a + i * 8.3333, i, i + 1), file=f); i += 1
'''
    STUBS = {
        'id': '[ $# = 2 ] && echo 501 || echo 0',
        'stat': 'echo somebody',
        'launchctl': 'shift 2; exec "$@"',
        'sudo': 'shift 3; exec "$@"',
        'chown': '',
        'sleep': 'case $1 in 60) exec /bin/sleep 60 ;; 0.*) exec /bin/sleep 0.04 ;; *) exec /bin/sleep 0.2 ;; esac',      # the script's fixed waits
        'mktemp': 'exec /usr/bin/mktemp -d "$T_DIR/work.XXXXXX"',
        # The stub is a script, so its command line starts with the interpreter.
        'pkill': 'exec /usr/bin/pkill "${@/#^/}"',
        'pgrep': 'exec /usr/bin/pgrep "${@/#^/}"',
        'caffeinate': 'echo $$ >> "$T_DIR/awake"; exec sleep 60',
        'pmset': '',
        'open': 'echo "$*" >> "$T_DIR/opened"',
        'sysadminctl': 'echo "screenLock delay is 300 seconds"',
        'sysctl': '''case "$*" in *idle_state) echo "state=lit hz=120 selected_hz=${T_HZ:-120} still=0";; *boottime) echo "{ sec = $(( $(date +%s) - 600 )), usec = 1 }";;
*bootargs) echo "a piano-version=1.2.3 b";; *loadavg) echo "{ 1.0 1.0 1.0 }";; *trustcache_add*) echo "$*" >> "$T_DIR/trusted";; *inject=report) [ -z "${T_OLD:-}" ];; *) exit 1;; esac''',
        'drag': 'sleep 1; echo "native_window_drag: elapsed=10.0s step_hz=119.80"',
    }

    def setUp(self):
        super().setUp()
        kit, stubs = self.dir / 'kit', self.dir / 'stubs'
        kit.mkdir()
        stubs.mkdir()
        shutil.copy(OUT / 'piano-ux-goals.sh', kit)
        for name, text in {'uxact-plain': self.ACT, 'uxtrace': self.UXT}.items():
            (kit / name).write_text(text)
            (kit / name).chmod(0o755)
        for name, text in self.STUBS.items():
            (stubs / name).write_text('#!/bin/bash\n' + text + '\n')
            (stubs / name).chmod(0o755)
        self.env = dict(os.environ, UX_STUBS=str(stubs), UX_DRAG=str(stubs / 'drag'), T_DIR=str(self.dir), T_UXT=UXT)

    def script(self, *args, **env):
        r = subprocess.run(['/bin/bash', str(self.dir / 'kit/piano-ux-goals.sh'), *args], capture_output=True, text=True, env={**self.env, **env}, timeout=120)
        self.clean()
        return r

    def clean(self):
        self.assertEqual(list(self.dir.glob('work.*')), [])
        awake = self.dir / 'awake'
        for pid in awake.read_text().split() if awake.exists() else []:
            self.assertRaises(ProcessLookupError, os.kill, int(pid), 0)

    def test_all_scenes(self):
        r = self.script('--keep', str(self.dir / 'kept'))
        lines = {x.split()[0]: x.split()[1] for x in r.stdout.splitlines()[1:-1]}
        self.assertEqual((lines['app:notes'], lines['app:finder'], lines['drag'], lines['scroll:safari'], lines['scroll:settings']), ('OK',) * 5, r.stdout)
        self.assertEqual((lines['anim:minimise'], lines['menu:bar']), ('OK', 'OK'), r.stdout)
        self.assertEqual({lines[x] for x in ('touch', 'wake', 'unlock', 'menu:monitor', 'anim:full-in')}, {'VOID'}, r.stdout)
        self.assertIn('moved 119.80 times', r.stdout)
        self.assertRegex(r.stdout, r'\d+ OK, 0 MISS, \d+ VOID in \d+ s')
        self.assertEqual((r.returncode, r.stderr), (2, ''))
        self.assertTrue((self.dir / 'kept/drag.p').exists())
        self.assertNotIn(str(self.dir), r.stdout)

    def test_against_an_earlier_run(self):
        old = self.dir / 'old'
        old.write_text('piano-version=1.0 | panel 120 Hz\nmenu:bar           MISS  median 131 ms (<= 100), slowest 140 ms | 5 samples; why\n  before:          OK    9 ms\n')
        r = self.script('--only', 'menus', '--against', str(old))
        self.assertIn('before: piano-version=1.0', r.stdout)
        out = r.stdout.splitlines()
        at = next(i for i, x in enumerate(out) if x.startswith('menu:bar'))
        self.assertEqual(out[at + 1], '  before:          MISS  median 131 ms (<= 100), slowest 140 ms')
        self.assertEqual(out[at + 3], '  before:          not in that run')
        self.assertIn('1 OK, 0 MISS, 2 VOID', out[-1])
        self.assertEqual(self.script('--against', str(self.dir / 'none')).returncode, 64)

    def test_an_open_app_is_opened_again(self):
        r = self.script('--only', 'apps', T_OPEN='1')
        self.assertEqual((self.dir / 'opened').read_text(), '-g /Some Where/System Settings.app\n')
        self.assertIn('opened again: System Settings', r.stdout)
        self.assertRegex(r.stdout, r'app:settings .*; it was open and was quit for this')

    def test_an_older_touch_driver_is_said(self):
        self.assertIn('slower than by hand', self.script('--only', 'menus', T_OLD='1').stdout)
        self.assertNotIn('slower than by hand', self.script('--only', 'menus').stdout)

    def test_only(self):
        r = self.script('--only', 'drag,menus')
        self.assertEqual({x.split()[0].split(':')[0] for x in r.stdout.splitlines()[1:-1]}, {'drag', 'menu'})
        self.assertEqual((self.dir / 'started').read_text(), 'menus\n')
        self.assertEqual(self.script('--only', 'nothing').returncode, 64)

    def test_without_a_trace_nothing_is_ok(self):
        r = self.script('--only', 'drag,scroll,apps,menus', T_NOTRACE='1')
        self.assertEqual({x.split()[1] for x in r.stdout.splitlines()[1:-1]}, {'VOID'}, r.stdout)

    def test_a_panel_at_60(self):
        self.assertIn('the panel is set to 60 Hz', self.script('--only', 'drag', T_HZ='60').stdout)

    def test_a_locked_screen(self):
        self.assertEqual(self.script(T_LOCKED='1').returncode, 64)

    def test_stopped_in_the_middle(self):
        p = subprocess.Popen(['/bin/bash', str(self.dir / 'kit/piano-ux-goals.sh'), '--only', 'scroll'], env={**self.env, 'T_HANG': '1'},
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        for _ in range(100):
            if (self.dir / 'started').exists():
                break
            time.sleep(.1)
        time.sleep(.5)
        p.send_signal(signal.SIGTERM)
        p.communicate(timeout=20)
        self.assertTrue((self.dir / 'told').exists())       # the session's half was told, so it can close its windows
        self.clean()


if __name__ == '__main__':
    unittest.main()
