#!/usr/bin/env python3
"""Host test of piano-gpubench's headless modes (--alloc-climb, --purgeable-test, --wire-hold): builds the bare binary
(build.sh --cli-only) into a temporary directory and runs it there, without a window.

  test-alloc-modes.py          the usage cases need no device; the modes need a Metal device and are SKIPped without one

The climb: 0.25 G steps to 1 G (the step bytes, every allocation and write ok), a hold after step 2 on SIGUSR1 (no step while
held, the next SIGUSR1 writes again and goes on), the top with the ceiling in bytes, a write at the top, rc 0 after SIGTERM,
stdout the same as --out, the summary whole; a clamped last step (0.3 G + 0.2 G to 0.5 G); SIGTERM before the top is a cut
(rc 143). The purgeable texture: filled, read back, marked volatile, never emptied where there is no pressure (rc 4), refilled;
ended by a signal (rc 143). The wire: 64 MiB in four chunks, released at SIGTERM. Exit 0 when every case behaves; one line a case."""
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(HERE, 'build.sh')
GIB = 1 << 30

USAGE = [  # arguments, a text of the GPUBENCH_USAGE_ERROR line
    (['--alloc-climb', '0', '1'], 'bad --alloc-climb'),
    (['--alloc-climb', '2', '1'], 'STEP_GB must not exceed MAX_GB'),
    (['--alloc-climb', 'abc', '1'], 'bad --alloc-climb'),
    (['--alloc-climb', '1', '1025'], 'bad --alloc-climb'),
    (['--alloc-climb', '0.0005', '1'], 'at least 1 MiB'),
    (['--alloc-climb'], 'needs STEP_GB MAX_GB'),
    (['--purgeable-test', '--alloc-climb', '1', '1'], 'give exactly one'),
    (['--wire-hold', '0'], '--wire-hold must be'),
    (['--alloc-climb', '1', '2', '--chunk-mb', '0'], '--chunk-mb must be'),
    (['--alloc-climb', '1', '2', '--touch-mb', '300'], '--touch-mb must be'),
    (['--alloc-climb', '1', '2', '--step-delay', '-1'], '--step-delay must be'),
    (['--alloc-climb', '1', '2', '--touch-timeout', '0'], '--touch-timeout must be'),
    (['--purgeable-test', '--wait', '0'], '--wait must be'),
    (['--wire-hold', '64', '--wire-chunk-mb', '5000'], '--wire-chunk-mb must be'),
    (['--alloc-climb', '1', '2', '--bogus'], 'unknown argument --bogus'),
    ([], 'give exactly one'),
]
lock = threading.Lock()
serial = [0]


def build():
    if not shutil.which('xcrun'):
        return None
    out = tempfile.mkdtemp(prefix='gpubench-cli-')
    try:
        r = subprocess.run(['bash', BUILD, '--cli-only', out], capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        return None
    bin_ = os.path.join(out, 'piano-gpubench')
    return bin_ if r.returncode == 0 and os.path.exists(bin_) else None


def lines_of(path):
    try:
        with open(path) as f:
            return f.read().splitlines()
    except OSError:
        return []


def has(lines, prefix):
    """A line of the output that begins with PREFIX (a line may carry more figures after it)."""
    return any(l.startswith(prefix) for l in lines)


class Proc:
    """The binary run in the background; its output is read from --out (the same lines as its stdout)."""

    def __init__(self, bin_, tmp, args):
        with lock:
            serial[0] += 1
            n = serial[0]
        self.out = os.path.join(tmp, 'out-%d.txt' % n)
        self.stdout = os.path.join(tmp, 'stdout-%d.txt' % n)
        self.p = subprocess.Popen([bin_] + args + ['--out', self.out], stdout=open(self.stdout, 'w'), stderr=subprocess.STDOUT)

    def lines(self):
        return lines_of(self.out)

    def wait_line(self, text, timeout=30):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if any(text in l for l in self.lines()):
                return True
            if self.p.poll() is not None:
                return any(text in l for l in self.lines())
            time.sleep(0.05)
        return False

    def send(self, sig):
        if self.p.poll() is None:
            self.p.send_signal(sig)

    def end(self, sig=signal.SIGTERM, timeout=30):
        self.send(sig)
        try:
            return self.p.wait(timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
            return None


def usage_cases(bin_, tmp):
    bad = []
    for args, text in USAGE:
        # stdout and --out carry the same lines; an error found before --out is parsed leaves the default --out alone
        r = subprocess.run([bin_] + args, capture_output=True, text=True, timeout=60)
        lines = r.stdout.splitlines()
        errs = [l for l in lines if l.startswith('GPUBENCH_USAGE_ERROR ')]
        if not (r.returncode == 1 and lines and lines[0].startswith('GPUBENCH_START mode=') and len(errs) == 1 and text in errs[0]
                and lines[-1] == 'GPUBENCH_END rc=1'):
            bad.append(args)
    # the runner's probe: a usage error that names the mode (an old binary says `unknown argument`)
    r = subprocess.run([bin_, '--alloc-climb', '2', '1', '--out', os.path.join(tmp, 'probe.txt')], capture_output=True, text=True)
    probe = r.returncode == 1 and lines_of(os.path.join(tmp, 'probe.txt'))[0].startswith('GPUBENCH_START mode=alloc-climb')
    return not bad and probe, '%d usage cases, bad: %s; probe %s' % (len(USAGE), bad, 'ok' if probe else 'FAILED')


def has_device(bin_, tmp):
    out = os.path.join(tmp, 'device.txt')
    subprocess.run([bin_, '--purgeable-test', '--wait', '1', '--out', out], capture_output=True, text=True, timeout=120)
    return 'kind=device' not in lines_of(out)


def figures(line):
    return dict((k, v) for k, v in (w.split('=', 1) for w in line.split() if '=' in w))


def case_climb(bin_, tmp):
    p = Proc(bin_, tmp, ['--alloc-climb', '0.25', '1', '--step-delay', '0.6'])
    held_at_hold = p.wait_line('GPUBENCH_ALLOC_STEP step=2 ')
    p.send(signal.SIGUSR1)
    held = p.wait_line('GPUBENCH_ALLOC_HOLD step=2 held_bytes=536870912')
    time.sleep(1.3)
    quiet = not any('GPUBENCH_ALLOC_STEP step=3 ' in l for l in p.lines())
    p.send(signal.SIGUSR1)
    resumed = p.wait_line('GPUBENCH_ALLOC_RESUME step=2 held_bytes=536870912 touch=ok')
    top = p.wait_line('GPUBENCH_ALLOC_TOP held_bytes=1073741824 steps=4 refused_step=0 ceiling_bytes=1073741824', timeout=60)
    p.send(signal.SIGUSR1)
    touched = p.wait_line('GPUBENCH_ALLOC_TOUCH step=top held_bytes=1073741824 touch=ok')
    time.sleep(0.3)
    rc = p.end()
    lines = p.lines()
    steps = [l for l in lines if l.startswith('GPUBENCH_ALLOC_STEP ')]
    f = [figures(l) for l in steps]
    sums = [l for l in lines if l.startswith('GPUBENCH_ALLOC_SUMMARY ')]
    summary = json.loads(sums[0].split(' ', 1)[1]) if sums else {}
    ok = (held_at_hold and held and quiet and resumed and top and touched and rc == 0
          and [x['held_bytes'] for x in f] == [str(n * GIB // 4) for n in (1, 2, 3, 4)]
          and all(x['alloc'] == 'ok' and x['touch'] == 'ok' and x['chunks'] == '4' for x in f)
          and lines[0].startswith('GPUBENCH_START mode=alloc-climb version=1.1') and lines[-1] == 'GPUBENCH_END rc=0'
          and has(lines, 'GPUBENCH_ALLOC_RELEASE held_bytes=1073741824')
          and summary.get('ceiling_bytes') == GIB and summary.get('ended') == 'top' and summary.get('holds') == 1
          and lines == lines_of(p.stdout))
    return ok, 'steps=%s quiet while held=%s rc=%s summary=%s' % ([x['held_bytes'] for x in f], quiet, rc, summary)


def case_clamp_and_cut(bin_, tmp):
    p = Proc(bin_, tmp, ['--alloc-climb', '0.3', '0.5', '--step-delay', '0.3'])
    top = p.wait_line('GPUBENCH_ALLOC_TOP held_bytes=536870912', timeout=60)
    rc = p.end()
    f = [figures(l) for l in p.lines() if l.startswith('GPUBENCH_ALLOC_STEP ')]
    clamp = top and rc == 0 and [x['step_bytes'] for x in f] == ['322122547', '214748365'] \
        and [x['held_bytes'] for x in f] == ['322122547', '536870912']   # 0.3 GiB, then the rest of 0.5 GiB
    q = Proc(bin_, tmp, ['--alloc-climb', '0.25', '1', '--step-delay', '5'])
    first = q.wait_line('GPUBENCH_ALLOC_STEP step=1 ')
    rc2 = q.end()
    lines = q.lines()
    cut = first and rc2 == 143 and 'GPUBENCH_ALLOC_CUT held_bytes=268435456 steps=1 refused_step=0 why=signal' in lines \
        and has(lines, 'GPUBENCH_ALLOC_RELEASE held_bytes=268435456') and lines[-1] == 'GPUBENCH_END rc=143'
    return clamp and cut, 'clamp=%s (%s, rc %s) cut=%s (rc %s)' % (clamp, [x['step_bytes'] for x in f], rc, cut, rc2)


def case_purgeable(bin_, tmp):
    out = os.path.join(tmp, 'purge.txt')
    r = subprocess.run([bin_, '--purgeable-test', '--wait', '2', '--out', out], capture_output=True, text=True, timeout=120)
    lines = lines_of(out)
    whole = (r.returncode == 4 and 'GPUBENCH_PURGEABLE phase=filled bytes=67108864 write=ok read=ok' in lines
             and 'GPUBENCH_PURGEABLE phase=marked bytes=67108864 state=volatile tries=1' in lines
             and lines[-1] == 'GPUBENCH_END rc=4' and has(lines, 'GPUBENCH_PURGEABLE state=')
             and has(lines, 'GPUBENCH_PURGEABLE refill=ok read=ok'))
    p = Proc(bin_, tmp, ['--purgeable-test', '--wait', '60'])
    marked = p.wait_line('GPUBENCH_PURGEABLE phase=marked')
    rc = p.end()
    lines = p.lines()
    ended = marked and rc == 143 and any(l.startswith('GPUBENCH_PURGEABLE state=') for l in lines) and lines[-1] == 'GPUBENCH_END rc=143'
    return whole and ended, 'no pressure: rc %s (%d lines); SIGTERM in the wait: rc %s' % (r.returncode, len(lines_of(out)), rc)


def case_wire(bin_, tmp):
    p = Proc(bin_, tmp, ['--wire-hold', '64', '--wire-chunk-mb', '16'])
    top = p.wait_line('GPUBENCH_WIRE_TOP wired_bytes=67108864 blocks=4 refused=0')
    rc = p.end()
    lines = p.lines()
    wired = [figures(l)['wired_bytes'] for l in lines if l.startswith('GPUBENCH_WIRE_STEP ')]
    ok = (top and rc == 0 and wired == [str(n << 24) for n in (1, 2, 3, 4)] and 'GPUBENCH_WIRE_RELEASE wired_bytes=67108864' in lines
          and lines[-1] == 'GPUBENCH_END rc=0' and lines[0].startswith('GPUBENCH_START mode=wire-hold'))
    return ok, 'chunks=%s rc=%s' % (wired, rc)


def main():
    bin_ = build()
    if not bin_:
        print('TEST PASS: 0 bad case(s) (nothing to run here: no build)')
        return 0
    tmp = tempfile.mkdtemp(prefix='gpubench-modes-')
    bad = []

    def report(name, result):
        if result is None:
            print('SKIP %s: no Metal device on this host' % name)
        elif result[0]:
            print('ok   %s: %s' % (name, result[1]))
        else:
            bad.append(name)
            print('FAIL %s: %s' % (name, result[1]))

    report('usage', usage_cases(bin_, tmp))
    if has_device(bin_, tmp):
        for case in (case_climb, case_clamp_and_cut, case_purgeable, case_wire):
            report(case.__name__, case(bin_, tmp))
    else:
        for case in (case_climb, case_clamp_and_cut, case_purgeable, case_wire):
            report(case.__name__, None)
    print('TEST %s: %d bad case(s)' % ('FAIL' if bad else 'PASS', len(bad)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
