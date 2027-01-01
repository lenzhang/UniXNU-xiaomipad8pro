#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of piano-energy. Usage: test_energy.py [BUILD-FOLDER] (run-tests.sh builds it once for all; without it, it starts run-tests.sh).

The fixtures are the drivers' own texts from tablet 1 (2026-12-30), cut to the fields that are read."""
import os, pathlib, re, shutil, signal, subprocess, sys, tempfile, threading, time, unittest

HERE = pathlib.Path(__file__).resolve().parent
if len(sys.argv) < 2 or not pathlib.Path(sys.argv[1]).is_dir():
    sys.exit(subprocess.run(['bash', str(HERE / 'run-tests.sh')]).returncode)      # builds it and runs every test here side by side
OUT = pathlib.Path(sys.argv.pop(1)).resolve()
ET = str(OUT / 'energytrace')


def scene(ma=(-800,) * 12, external=0, pictures=6000, seconds=60, extra=''):
    """One scene's raw file: 60 s, 12 readings at 4 V."""
    out = ['T A 1000.0', 'K A gpu_busy_us 1000000', 'K A gpu_submits 100', 'K A gpu_ifpc_ms 0', 'K A gpu_slept_ms 500', 'K A launch_ms 5', 'K A wifi_irqs 10',
           'R A 0 384:1000,1785:500', 'R A 1 1017:0,4320:7']
    out += [f'I A {i} 1000 100 200 50 50' for i in range(8)]
    out += ['P A 0 1000000 0 kernel_task', 'P A 77 5000 10 Some App', 'P A 88 9000000 9 old']
    out += [f'G {6000 + 5000 * i} {x} {x} 4000 {7000 - i} {external} 31.50' for i, x in enumerate(ma)]
    out += ['U 160'] * 45 + ['U 222'] * 15
    out += [f'T B {1000 + seconds * 1000}.0', 'K B gpu_busy_us 7000000', 'K B gpu_submits 700', 'K B gpu_ifpc_ms 30000', 'K B gpu_slept_ms 6500', 'K B launch_ms 5',
            'K B wifi_irqs 610', 'K B skin_mC 29500', 'K B cpuidle 0', 'K B hz 120', 'R B 0 384:46000,1785:15500', 'R B 1 1017:60000,4320:7']
    out += [f'I B {i} 7000 700 1400 650 5450' for i in range(8)]
    out += ['P B 0 7000000 0 kernel_task', 'P B 77 3005000 610 Some App', 'P B 88 1000 600 new under an old number']
    if pictures is not None:
        out.append(f'F {pictures} 0 {seconds}.000')
    return '\n'.join(out) + '\n' + extra


class Case(unittest.TestCase):
    def setUp(self):
        self.dir = pathlib.Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.dir)

    def row(self, text, *args):
        f = self.dir / 'x.e'
        f.write_text(text)
        r = subprocess.run([ET, 'row', 'x', str(f), *args], capture_output=True, text=True)
        self.assertEqual((r.returncode, r.stderr), (0, ''))
        self.assertEqual(r.stdout.count('\n'), 1)
        return r.stdout


class Row(Case):
    def test_everything_in_the_line(self):
        t = self.row(scene())
        self.assertRegex(t, r'^x +3200 mW \+-0 \| 12 readings in 60 s, charge 11 mAh \(\+-2\)')
        self.assertIn('cpu0-5 idle 90 %, 384 MHz 75 %, 1785 MHz 25 %', t)
        self.assertIn('cpu6-7 idle 90 %, 1017 MHz 100 %', t)
        self.assertIn('idle state WFI on all', t)
        self.assertIn('GPU 160 MHz 75 %, 222 MHz 25 %, busy 10 %, off between frames 50 %, asleep 10 %, 10 jobs/s', t)
        self.assertIn('panel 120 Hz, 100.0 pictures/s', t)
        self.assertIn('interrupts/s: timer 160, between CPUs 80, devices 560, Wi-Fi 10', t)
        self.assertIn('wakeups 20/s: Some App 10, new under an old number 10', t)
        self.assertIn('most CPU: kernel_task 10.0 %, Some App 5.0 %', t)
        self.assertIn('skin 29.5 C, battery 31.5 C', t)
        self.assertNotIn('app start', t)

    def test_the_idle_state_of_each_cluster(self):
        for level, first, said in (('1', None, 'ret (cpu6-7), WFI (cpu0-5)'), ('1', '1', 'ret (cpu6-7), ret (cpu0-5)'), ('2', '1', 'cl5 (cpu6-7), ret (cpu0-5)')):
            text = scene().replace('K B cpuidle 0', f'K B cpuidle {level}' + (f'\nK B cpuidle05 {first}' if first else ''))
            self.assertIn('idle down to ' + said, self.row(text))

    def test_the_gpus_time_at_each_clock_goes_before_the_looks(self):
        t = self.row(scene() + 'R A 2 160:1000,342:50,900:7\nR B 2 160:52000,342:6050,900:3007\n')
        self.assertIn('GPU 160 MHz 85 %, 342 MHz 10 %, 900 MHz 5 %, busy 10 %', t)
        self.assertIn('GPU 160 MHz 75 %, 222 MHz 25 %', self.row(scene() + 'R A 2 160:1000,342:50\n'))

    def test_the_error_is_students(self):
        # Scatter of 400 mW around 3200, n = 12: sd 417.8, t(11) 2.201, so 265.
        t = self.row(scene([-700, -900] * 6))
        m = re.match(r'x +(\d+) mW \+-(\d+)', t)
        self.assertEqual(int(m[1]), 3200)
        self.assertAlmostEqual(int(m[2]), 265, delta=3)

    def test_void(self):
        for text, args, why in ((scene(external=1), (), 'charger'), (scene([-800] * 5), (), '5 readings'), (scene(pictures=60), ('10',), '1.0 pictures/s'),
                                (scene(pictures=None), ('10',), 'no flip trace'), (scene(extra='V it was stopped after 9 s\n'), (), 'stopped after 9 s'), ('', (), 'not finished')):
            self.assertRegex(self.row(text, *args), r'^x +VOID  .*' + why)
        self.assertRegex(self.row(scene(pictures=0)), r'^x +3200 mW')


class Slept(Case):
    def slept(self, a, b):
        f = self.dir / 's'
        base = 'external={} soc=80 mah={} ma=-700 mv=4000 temp=25 at=1 wall={} suspends={} asleep_ms={} cxsd={}\n'
        f.write_text(base.format(*a) + base.format(*b))
        return subprocess.run([ET, 'slept', 'sleep', '1200', str(f)], capture_output=True, text=True).stdout

    def test_slept(self):
        self.assertRegex(self.slept((0, 7000, 0, 3, 1000, 5), (0, 6950, 1230, 5, 1201000, 7)),
                         r'^sleep +600 mW \+-36 \| charge 50 mAh \(\+-3\) in 1200 s asleep, 2 suspends, awake around them for 30 s .*CX off 2 times')
        self.assertIn('VOID  asleep for 0 of 1200 s in 0 suspends', self.slept((0, 7000, 0, 3, 0, 0), (0, 6990, 1230, 3, 0, 0)))
        self.assertIn('VOID  the charger', self.slept((0, 7000, 0, 3, 0, 0), (1, 6990, 1230, 4, 1200000, 0)))
        self.assertIn('VOID  no suspends=', self.slept((0, 7000, 0, '', 0, 0), (0, 6990, 1230, 4, 1200000, 0)))


class Sample(Case):
    def test_from_the_drivers_texts(self):
        s = self.dir / 'texts'
        shutil.copytree(HERE / 'fixtures', s)
        stop = threading.Event()
        now = lambda: time.clock_gettime(time.CLOCK_UPTIME_RAW) * 1000

        def put(name, text):
            (s / 'new').write_text(text)
            os.replace(s / 'new', s / f'{name}.txt')

        def tablet():
            # Ten pictures a second by the clock: a computer may hold the waits of background work back.
            seq, at, lines = 100, now(), []
            while not stop.is_set():
                t = now()
                put('gauge', f'{t:.0f} -750 -740 4000 7000 0 30.1 85')
                while at <= t:
                    stamp = f'{int(at)}.{int(at) % 1000:03d}{int(at % 1 * 1000):03d}'
                    lines = lines[-40:] + [f'#{seq} t={stamp} complete={stamp} swap={seq} both base=1 frame={seq} latch=100 flags=LBO']
                    seq, at = seq + 1, at + 100
                put('machdep.native_gop_flip_trace', '\n'.join(lines) + '\n')
                stop.wait(0.1)
        th = threading.Thread(target=tablet)
        th.start()
        try:
            time.sleep(0.3)
            r = subprocess.run([ET, 'sample', '8', str(self.dir / 'e')], env=dict(os.environ, ENERGY_STUBS=str(s)), capture_output=True, text=True)
        finally:
            stop.set()
            th.join()
        self.assertEqual((r.returncode, r.stderr), (0, ''))
        self.assertTrue((self.dir / 'e.ready').exists())
        raw = (self.dir / 'e').read_text()
        for x in ('skin_mC 27190', 'launch_ms 64431', 'cpuidle 0', 'gpu_busy_us 23904074', 'gpu_submits 8200', 'gpu_ifpc_ms 1659745', 'gpu_slept_ms 7124041', 'wifi_irqs 89398',
                  'bt_turns 2292193', 'touch_irqs 33903', 'hz 30'):
            self.assertRegex(raw, rf'(?m)^K B {x}$')
        self.assertRegex(raw, r'(?m)^R A 0 384:6199912,.*:134356$')
        self.assertRegex(raw, r'(?m)^R A 1 1017:5188093,')
        self.assertEqual(raw.count('U 160'), 8)
        t = self.row(raw, '5')
        self.assertRegex(t, r'^x +3000 mW \+-0 \| [78] readings in 8 s')
        self.assertRegex(t, r' ([5-9]|10)\.\d pictures/s')

    def test_stopped(self):
        p = subprocess.Popen([ET, 'sample', '60', str(self.dir / 'e')], env=dict(os.environ, ENERGY_STUBS=str(HERE / 'fixtures')))
        while not (self.dir / 'e.ready').exists():
            time.sleep(0.02)
        p.terminate()
        self.assertEqual(p.wait(5), 0)
        self.assertRegex(self.row((self.dir / 'e').read_text()), 'VOID  it was stopped')


class Script(Case):
    """piano-energy.sh itself: the tablet's commands, the session's half and the readings are stubs, the lines are real."""
    ACT = r'''#!/usr/bin/env python3
import os, signal, sys, time
d = os.environ['T_DIR'] + '/'
op, a = sys.argv[1], sys.argv[2:]
def state(name, first):
    if a:
        if name == 'rate' and a[0] == '144': sys.exit(1)
        open(d + name, 'w').write(a[0]); open(d + name + '.all', 'a').write(a[0] + '\n')
    else: print(open(d + name).read() if os.path.exists(d + name) else first)
    sys.exit()
if op == 'check': print('check post=1' if 'uxact' in sys.argv[0] else 'locked=%s hz=120 size=1x1 apps=2' % os.environ.get('T_LOCKED', '0')); sys.exit()
if op == 'rate': state('rate', '120')
if op == 'brightness': state('brightness', '0.7312')
open(d + 'started', 'a').write(' '.join([op] + a[:1]) + '\n')
if op == 'scroll' and os.environ.get('T_UNSAVED'): print('V', a[0], 'the app is open with unsaved work'); sys.exit()
if op == 'scroll': print('R /Applications/Safari.app')
print('M 1.0 begin', op, flush=True)
if os.environ.get('T_GONE') == op: sys.exit()
def end(*_): open(d + 'closed', 'a').write(op + '\n'); sys.exit()
signal.signal(signal.SIGTERM, end)
time.sleep(60 if op != 'scroll' else 2.5)
open(d + 'closed', 'a').write(op + ' by itself\n')
'''
    TRACE = r'''#!/bin/bash
case $1 in
battery) echo "external=$(cat "$T_DIR/external" 2>/dev/null || echo 0) soc=${T_SOC:-85} mah=7000 ma=-800 mv=4000 temp=25.0 at=1" ;;
auto) if [ $# = 2 ]; then echo "$2" >> "$T_DIR/auto.all"; else echo 1; fi ;;
sample) [ -z "${T_LONG:-}" ] || { exec /bin/sleep 60; }
  /bin/sleep 0.3
  case $3 in *nowifi*) cp "$T_DIR/scene-low" "$3" ;; *) cp "$T_DIR/scene" "$3" ;; esac
  [ -z "${T_PLUG:-}" ] || echo 1 > "$T_DIR/external" ;;
*) exec "$T_ET" "$@" ;;
esac
'''
    STUBS = {
        'id': '[ $# = 2 ] && echo 501 || echo 0',
        'stat': 'echo somebody',
        'launchctl': 'shift 2; exec "$@"',
        'sudo': 'shift 3; exec "$@"',
        'sleep': 'case $1 in 0.*) exec /bin/sleep 0.03 ;; *) [ "$1" -lt 100 ] || { echo $$ >> "$T_DIR/awake"; exec /bin/sleep 60; }; exec /bin/sleep 0.05 ;; esac',
        'mktemp': 'exec /usr/bin/mktemp -d "$T_DIR/work.XXXXXX"',
        'pgrep': 'exec /usr/bin/pgrep "${@/#^/}"',          # a stub's command line starts with the interpreter
        'caffeinate': 'case "$*" in *-w*) echo $$ >> "$T_DIR/awake"; exec /bin/sleep 60 ;; -u*) rm -f "$T_DIR/off" ;; esac',
        'pmset': '''case $1 in displaysleepnow) [ -n "${T_BRIGHT:-}" ] || touch "$T_DIR/off" ;;
sleepnow) [ -n "${T_NOSLEEP:-}" ] || { cat "$T_DIR/next" >> "$T_DIR/slept"; } ;; -g) echo " powermode 0" ;; esac''',
        'networksetup': '''case $1 in -list*) printf 'Hardware Port: Wi-Fi\\nDevice: en7\\n' ;; -get*) echo "Wi-Fi Power (en7): On" ;; -set*) echo "$2 $3" >> "$T_DIR/wifi" ;; esac''',
        'open': 'echo "$*" >> "$T_DIR/opened"',
        'sysctl': '''case "$*" in
*idle_state) echo "state=lit hz=1 selected_hz=${T_HZ:-$(cat "$T_DIR/rate" 2>/dev/null || echo 120)} display=$([ -e "$T_DIR/off" ] && echo off || echo on) armed=1" ;;
*boottime) echo "{ sec = $(( $(date +%s) - 630 )), usec = 1 }" ;;
*bootargs) echo "a piano-version=1.2.3 b" ;; *loadavg) echo "{ 1.0 1.0 1.0 }" ;;
*piano_sleep) awk '{ n++; t += $1 * 1000 } END { printf "on; state 3; suspends %d (aborted 0), last 0 ms by none, total %d ms; wakes: x; rpmh aosd 0 entries 0.000 s, cxsd %d entries 0.000 s\\n", n, t, n }' "$T_DIR/slept" ;;
*sleep_max_next=*) echo "${2#*=}" > "$T_DIR/next" ;;
*trustcache_add*) echo "$*" >> "$T_DIR/trusted" ;; *inject=report) ;; *) exit 1 ;; esac''',
        'drag': 'echo drag >> "$T_DIR/started"; exec /bin/sleep 60',
    }

    def setUp(self):
        super().setUp()
        self.kit, stubs = self.dir / 'kit', self.dir / 'stubs'
        self.kit.mkdir()
        stubs.mkdir()
        for name in ('piano-energy.sh', 'uxtrace', 'uxact.cdhash'):
            shutil.copy(OUT / name, self.kit)
        for name, text in {'uxact-plain': self.ACT, 'uxact': self.ACT, 'energyact': self.ACT, 'energytrace': self.TRACE}.items():
            (self.kit / name).write_text(text)
            (self.kit / name).chmod(0o755)
        for name, text in self.STUBS.items():
            (stubs / name).write_text('#!/bin/bash\n' + text + '\n')
            (stubs / name).chmod(0o755)
        (self.dir / 'scene').write_text(scene())
        (self.dir / 'scene-low').write_text(scene([-700] * 12))
        (self.dir / 'slept').write_text('')
        (self.kit / 'clip-1080p30.mp4').write_text('x')
        self.env = dict(os.environ, ENERGY_BIN=str(stubs), ENERGY_DRAG=str(stubs / 'drag'), T_DIR=str(self.dir), T_ET=ET)
        self.keep = str(self.dir / 'kept')

    def run_(self, *args, **env):
        r = subprocess.run(['/bin/bash', str(self.kit / 'piano-energy.sh'), '--keep', self.keep, *args], capture_output=True, text=True, env={**self.env, **env}, timeout=120)
        self.clean()
        return r

    def read(self, name):
        f = self.dir / name
        return f.read_text().split('\n')[:-1] if f.exists() else []

    def clean(self):
        self.assertEqual(list(self.dir.glob('work.*')), [])
        for pid in self.read('awake'):
            self.assertRaises(ProcessLookupError, os.kill, int(pid), 0)

    def lines(self, r):
        return {x.split()[0]: ' '.join(x.split()[1:4]) for x in r.stdout.splitlines() if re.match(r'\S+ +(VOID|\d+ mW)', x)}

    def test_all_scenes(self):
        r = self.run_('--trust')
        self.assertEqual((r.returncode, r.stderr), (0, ''), r.stdout)
        self.assertEqual(self.lines(r), {x: '3200 mW +-0' for x in ('desktop@120', 'page@120', 'scroll@120', 'drag@120', 'video@120', 'dark')}, r.stdout)
        self.assertIn('piano-version=1.2.3 | up 10 min | load 1.0 | battery 85 %, 25.0 C | brightness 0.5 | powermode 0 | locked=0', r.stdout)
        self.assertEqual(self.read('started'), ['desktop 140', 'scroll page', 'scroll scroll', 'drag', 'video ' + str(self.kit / 'clip-1080p30.mp4')])
        self.assertEqual(self.read('closed'), ['desktop', 'scroll by itself', 'scroll by itself', 'video'])
        self.assertEqual((self.read('brightness.all'), self.read('auto.all'), self.read('rate.all')), (['0.5', '0.7312'], ['0', '1'], []))
        self.assertEqual(self.read('opened'), ['-g /Applications/Safari.app'])
        self.assertEqual(len(self.read('trusted')), 1)
        self.assertFalse((self.dir / 'off').exists())
        self.assertIn('--only dark,dark-nowifi', r.stdout)
        self.assertTrue((self.dir / 'kept/page@120.e').exists())
        self.assertNotIn('somebody', r.stdout)

    def test_refusals(self):
        (self.dir / 'external').write_text('1')
        r = self.run_()
        self.assertEqual(r.returncode, 2)
        self.assertRegex(r.stdout, r'^the charger is plugged in: .*void')
        (self.dir / 'external').unlink()
        r = self.run_(T_SOC='19')
        self.assertEqual((r.returncode, r.stdout), (2, 'the battery is at 19 %: charge it to 20 % or more first\n'))
        self.assertEqual((self.read('started'), self.read('brightness.all')), ([], []))
        for bad in (['--only', 'x'], ['--hz'], ['--hz', 'a'], ['--seconds', '0'], ['--brightness', '2'], ['--against', '/none'], ['--video', '/none']):
            self.assertEqual(self.run_(*bad).returncode, 64, bad)

    def test_rates(self):
        r = self.run_('--only', 'desktop', '--hz', '60,120,144')
        self.assertEqual(self.lines(r), {'desktop@60': '3200 mW +-0', 'desktop@120': '3200 mW +-0', 'desktop@144': 'VOID the panel'}, r.stdout)
        self.assertEqual((r.returncode, self.read('rate.all')), (1, ['60', '120', '120']))
        self.assertIn('VOID  the panel ran at 60 Hz', self.run_('--only', 'desktop', '--hz', '120', T_HZ='60').stdout)

    def test_void_scenes(self):
        self.assertIn('VOID  the app is open with unsaved work', self.run_('--only', 'page', T_UNSAVED='1').stdout)
        self.assertIn('VOID  its window was gone before the end', self.run_('--only', 'video', T_GONE='video').stdout)
        r = self.run_('--only', 'page,dark', T_LOCKED='1')
        self.assertEqual(self.lines(r), {'page': 'VOID the screen', 'dark': '3200 mW +-0'})
        self.assertIn('VOID  the display did not go off', self.run_('--only', 'dark', T_BRIGHT='1').stdout)

    def test_the_charger_comes_in(self):
        r = self.run_('--only', 'desktop,page', T_PLUG='1')
        self.assertEqual(self.lines(r), {'desktop@120': '3200 mW +-0', 'page@120': 'VOID the charger'})

    def test_stopped_in_a_scene(self):
        for sig in (signal.SIGTERM, signal.SIGHUP):
            for name in ('brightness', 'brightness.all', 'auto.all', 'rate', 'rate.all', 'closed', 'started'):
                (self.dir / name).unlink(missing_ok=True)
            p = subprocess.Popen(['/bin/bash', str(self.kit / 'piano-energy.sh'), '--keep', self.keep, '--only', 'desktop', '--hz', '60'], env={**self.env, 'T_LONG': '1'},
                                 stdout=subprocess.PIPE, text=True)
            while not self.read('started'):
                time.sleep(0.05)
            time.sleep(0.5)
            p.send_signal(sig)
            p.communicate(timeout=120)   # the scene's own end takes about 2 s; a loaded Mac took more than 20
            self.assertEqual(p.returncode, 130)
            self.clean()
            self.assertEqual((self.read('brightness.all'), self.read('auto.all'), self.read('rate.all'), self.read('closed')),
                             (['0.5', '0.7312'], ['0', '1'], ['60', '120'], ['desktop']))

    def test_what_wifi_adds(self):
        r = self.run_('--only', 'dark,dark-nowifi')
        self.assertIn('Wi-Fi, associated and idle but for this ssh, adds 400 mW +-0', r.stdout)
        self.assertEqual(self.read('wifi'), ['en7 off', 'en7 on'])

    def test_sleep(self):
        r = self.run_('--only', 'dark', '--sleep', '15')
        self.assertEqual(self.read('slept'), ['600', '300'])
        self.assertRegex(r.stdout, r'sleep +0 mW \+-48 \| charge 0 mAh \(\+-3\) in 900 s asleep, 2 suspends')
        r = self.run_('--only', 'dark', '--sleep', '10', T_NOSLEEP='1')
        self.assertRegex(r.stdout, r'sleep +VOID  asleep for 0 of 600 s')
        self.assertEqual(self.read('next'), ['0'])

    def test_against(self):
        self.run_('--only', 'desktop,dark')
        (self.dir / 'scene').write_text(scene([-700, -720] * 6))
        r = self.run_('--only', 'desktop,page', '--against', self.keep)
        out = r.stdout.splitlines()
        self.assertTrue(out[1].startswith('before: piano-version=1.2.3'))
        self.assertRegex(out[3], r'^  before:        3200 mW \+-0: now -360 mW \+-2\d, less$')
        self.assertEqual(out[5], '  before:        not in that run')
        old = self.dir / 'old'
        old.write_text('piano-version=1.0\ndesktop@120 2850 mW +-300 | x\n')
        self.assertIn('2850 mW +-300: now -10 mW +-301, no difference that this can see', self.run_('--only', 'desktop', '--against', str(old)).stdout)


unittest.main()
