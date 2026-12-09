#!/usr/bin/env python3
"""Host test of tooling/native/mem-headroom-run.sh over the fake pad (fakepad.py beside this file: a shim for every command the
runner reads on a tablet).

  test-headroom-run.py            every case; the real-binary cases need a Metal device and are SKIPped without one

Cases: a good pad passes every check and the level is normal after each of the two levels; a refused climb fails only the target
and records its ceiling in bytes; a pad with every defect fails exactly the checks the defects break; a wire allocator that ignores
SIGTERM is a deadlock; a harness killed during a level is cleaned up by its own timers (the level back to normal, the climb ended,
nothing left running); no ledger and an old binary are VOID; steps.csv is whole. With a Metal device the real piano-gpubench runs
the whole session over the fake pad: only the two purgeable checks fail (nothing empties a real texture where there is no real
pressure). Exit 0 when every case behaves; prints one line a case."""
import concurrent.futures
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fakepad

RUNNER = os.path.normpath(os.path.join(HERE, '..', 'mem-headroom-run.sh'))
BUILD = os.path.join(HERE, 'build.sh')
GIB = 1 << 30
SHIMS = ('sysctl', 'vm_stat', 'pgrep', 'log', 'memory_pressure', 'piano-gpubench')
FAST = ['--quiet-s', '5', '--level-s', '2', '--purgeable-s', '8', '--ledger-wait', '0.3', '--step-delay', '0.5', '--wire-max-gb', '0.25']
GOOD = ['--max-gb', '4', '--target-gb', '2', '--hold-at-gb', '2']
EVERY_DEFECT = ('no-park,no-background,no-reclaimed,level-stuck,purge-stuck,callfailed,no-shortage,wired-stays,ws-restart')
BROKEN_FAILS = {'parked', 'resume', 'warn-level', 'critical-level', 'reclaimed', 'class-order', 'purgeable-empty', 'shortage',
                'handlers', 'shortage-reclaimed', 'purgeable-shortage', 'wired-back', 'windowserver'}   # checks (no phase in a name)
SAMPLES = ['idle', 'step-1', 'step-2', 'step-3', 'step-4', 'climb-hold', 'climb-quiet', 'climb-resume', 'd-pre-warn', 'd-warn',
           'd-after-warn', 'd-pre-critical', 'd-critical', 'd-after-critical', 'f-pre', 'f-post', 'release']


class Pad:
    def __init__(self, variant, quiet=4.0, alloc_out='', wire_out=''):
        self.root = tempfile.mkdtemp(prefix='headroom-pad-')
        self.shim = os.path.join(self.root, 'shim')
        os.mkdir(self.shim)
        for name in SHIMS:
            shutil.copy(os.path.join(HERE, 'fakepad.py'), os.path.join(self.shim, name))
            os.chmod(os.path.join(self.shim, name), 0o755)
        self.bin = os.path.join(self.shim, 'piano-gpubench')
        self.state = os.path.join(self.root, 'state.json')
        self.out = os.path.join(self.root, 'out')
        with open(self.state, 'w') as f:
            json.dump(dict(fakepad.BASE, variant=variant, quiet_s=quiet, alloc_out=alloc_out, wire_out=wire_out), f)

    def read(self):
        with open(self.state) as f:
            return json.load(f)

    def env(self, extra=None):
        env = dict(os.environ)
        env['PATH'] = self.shim + os.pathsep + env.get('PATH', '')
        env['FAKEPAD_STATE'] = self.state
        env.update(extra or {})
        return env

    def text(self, name):
        with open(os.path.join(self.out, name)) as f:
            return f.read()

    def leftovers(self):
        """Processes of this pad still running (its shims, or a timer started for it)."""
        ps = subprocess.run(['ps', '-axo', 'pid=,command='], capture_output=True, text=True).stdout
        return [l for l in ps.splitlines() if self.shim in l]

    def cleared(self, seconds=10):
        """True once nothing of this pad runs any more (a process signalled as the script ended may take a moment)."""
        deadline = time.time() + seconds
        while time.time() < deadline:
            if not self.leftovers():
                return True
            time.sleep(0.5)
        return False


def run(pad, bin_, args, timeout=420, extra=None):
    cmd = ['bash', RUNNER, '--bin', bin_, '--out', pad.out] + args
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=pad.env(extra))


def parse(r):
    checks = {}
    for m in re.finditer(r'^HEADROOM_CHECK phase=(\S+) check=(\S+) verdict=(\S+) detail="(.*)"$', r.stdout, re.M):
        checks[m.group(2)] = m.group(3)
    lasts = [l for l in r.stdout.splitlines() if re.match(r'^HEADROOM (PASS|FAIL|VOID) ', l)]
    final = {}
    if lasts:
        words = shlex.split(lasts[-1])
        final = {'verdict': words[1]}
        for w in words[2:]:
            if '=' in w:
                k, v = w.split('=', 1)
                final[k] = v
    return checks, final, (lasts[-1] if lasts else '(no final line: %r)' % r.stdout[-300:])


def not_pass(checks):
    return {k: v for k, v in checks.items() if v != 'PASS'}


def csv_rows(out):
    with open(os.path.join(out, 'steps.csv')) as f:
        return [l.split(',') for l in f.read().splitlines()]


def csv_ok(pad):
    rows = csv_rows(pad.out)
    tags = [r[2] for r in rows[1:] if r[23] == 'sample']
    return (len({len(r) for r in rows}) == 1 and len(rows[0]) == 25 and rows[0][23] == 'verdict'
            and all(t in tags for t in SAMPLES)), 'rows=%d columns=%s samples=%d' % (len(rows), len(rows[0]), len(tags))


def case_good():
    pad = Pad('good')
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line = parse(r)
    levels = pad.read()['levels']
    whole, csv_detail = csv_ok(pad)
    ok = (r.returncode == 0 and final.get('verdict') == 'PASS' and not not_pass(checks) and final.get('failed') == ''
          and final.get('ceiling_bytes') == str(4 * GIB) and final.get('reached_step') == '2' and final.get('step_at_10g') == '0'
          and final.get('refused_memory_at_target') == '0' and levels[:1] == ['warn'] and 'critical' in levels
          and all(levels[i + 1] == 'normal' for i, l in enumerate(levels[:-1]) if l != 'normal')
          and levels.index('critical') > levels.index('normal') and whole and pad.cleared())
    return ok, 'rc=%d %s checks=%d levels=%s csv %s' % (r.returncode, line[:110], len(checks), ','.join(levels), csv_detail)


def case_refused():
    pad = Pad('refused')
    r = run(pad, pad.bin, FAST + ['--max-gb', '4', '--target-gb', '4', '--hold-at-gb', '0'])
    checks, final, line = parse(r)
    ok = (r.returncode == 1 and final.get('verdict') == 'FAIL' and not_pass(checks) == {'target': 'FAIL', 'refused-memory': 'NA'}
          and final.get('failed') == 'target' and final.get('ceiling_bytes') == str(2 * GIB)
          and final.get('reached_step') == '0' and final.get('refused_step') == '3' and pad.cleared())
    return ok, 'rc=%d %s' % (r.returncode, line[:150])


def case_broken():
    pad = Pad(EVERY_DEFECT)
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line = parse(r)
    failed = {k: v for k, v in not_pass(checks).items() if v == 'FAIL'}
    left = [] if pad.cleared() else pad.leftovers()
    ok = (r.returncode == 1 and final.get('verdict') == 'FAIL' and set(failed) == BROKEN_FAILS
          and not_pass(checks).get('wired') == 'NA' and not left)
    return ok, 'rc=%d not pass: %s leftovers: %s' % (r.returncode, sorted(not_pass(checks).items()), [l[:160] for l in left])


def case_deadlock():
    pad = Pad('deadlock')
    r = run(pad, pad.bin, FAST + GOOD, timeout=600)
    checks, final, line = parse(r)
    ok = (r.returncode == 1 and not_pass(checks) == {'no-deadlock': 'FAIL'} and 'what=killed name=wire' in r.stdout
          and pad.cleared())
    return ok, 'rc=%d %s' % (r.returncode, line[:150])


def case_killed_harness():
    """The harness is jetsammed at the warn level: its own timers restore the level and end the climb."""
    pad = Pad('good')
    proc = subprocess.Popen(['bash', RUNNER, '--bin', pad.bin, '--out', pad.out] + FAST + GOOD + ['--budget-s', '20'],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=pad.env())
    try:
        deadline = time.time() + 120
        while time.time() < deadline:
            if os.path.exists(os.path.join(pad.out, 'mp.pid')) and 'warn' in pad.read()['levels']:
                break
            time.sleep(0.5)
        else:
            return False, 'the warn level never came'
        time.sleep(1)
        proc.kill()
        proc.wait()
        deadline = time.time() + 60 + 2 + 60
        while time.time() < deadline:
            st = pad.read()
            try:
                ended = 'GPUBENCH_ALLOC_RELEASE' in pad.text('allocator.txt')
            except OSError:
                ended = False
            if st['level'] == 0 and st['levels'][-1] == 'normal' and ended and pad.cleared(1):
                return True, 'the timers restored the level and ended the climb after the harness was killed'
            time.sleep(1)
        return False, 'level=%s last=%s ended=%s leftovers=%d' % (st['level'], st['levels'][-1], ended, len(pad.leftovers()))
    finally:
        if proc.poll() is None:
            proc.kill()


def case_void():
    pad = Pad('no-ledger')
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line = parse(r)
    ok = r.returncode == 2 and final.get('verdict') == 'VOID' and checks.get('ledger') == 'NA'
    old = Pad('good')
    r2 = run(old, old.bin, FAST + GOOD, extra={'FAKEPAD_OLD': '1'})
    ok = ok and r2.returncode == 2 and 'HEADROOM VOID' in r2.stdout and 'no --alloc-climb' in r2.stdout
    none = Pad('good')
    r3 = run(none, os.path.join(none.root, 'missing'), FAST)
    r4 = run(Pad('good'), pad.bin, ['--bogus'])
    r5 = subprocess.run(['bash', RUNNER, '--help'], capture_output=True, text=True)
    ok = (ok and r3.returncode == 2 and 'no executable' in r3.stdout + r3.stderr and r4.returncode == 2
          and 'unknown argument' in r4.stderr and r5.returncode == 0 and 'mem-headroom-run.sh' in r5.stdout)
    return ok, 'no ledger: rc=%d %s; old binary: rc=%d; no bin: rc=%d; bad argument: rc=%d; help: rc=%d' % (
        r.returncode, line[:60], r2.returncode, r3.returncode, r4.returncode, r5.returncode)


def real_cli():
    """The real piano-gpubench, built for this test; None without a Metal device (or without the compiler)."""
    if not shutil.which('xcrun'):
        return None
    out = tempfile.mkdtemp(prefix='headroom-cli-')
    try:
        r = subprocess.run(['bash', BUILD, '--cli-only', out], capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        return None
    bin_ = os.path.join(out, 'piano-gpubench')
    if r.returncode or not os.path.exists(bin_):
        return None
    try:
        d = subprocess.run([bin_, '--purgeable-test', '--wait', '1', '--out', os.path.join(out, 'device.txt')],
                           capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return None
    if 'kind=device' in d.stdout or 'GPUBENCH_END' not in d.stdout:
        return None
    return bin_


def case_real(bin_):
    out = tempfile.mkdtemp(prefix='headroom-real-')
    pad = Pad('good', quiet=3.0, alloc_out=os.path.join(out, 'allocator.txt'), wire_out=os.path.join(out, 'wire.txt'))
    args = (['--step-gb', '0.25', '--max-gb', '1', '--target-gb', '0.5', '--hold-at-gb', '0.5', '--quiet-s', '6',
             '--level-s', '2', '--purgeable-s', '6', '--wire-max-gb', '0.25', '--ledger-wait', '0.5', '--step-delay', '1'])
    r = subprocess.run(['bash', RUNNER, '--bin', bin_, '--out', out] + args, capture_output=True, text=True, timeout=600,
                       env=pad.env())
    checks, final, line = parse(r)
    ok = (r.returncode == 1 and final.get('verdict') == 'FAIL'
          and not_pass(checks) == {'purgeable-empty': 'FAIL', 'purgeable-shortage': 'FAIL'}
          and final.get('ceiling_bytes') == str(GIB) and final.get('reached_step') == '2')
    return ok, 'rc=%d not pass: %s %s' % (r.returncode, sorted(not_pass(checks).items()), line[:120])


def main():
    bad = []
    real = real_cli()

    def report(name, result):
        if result is None:
            print('SKIP %s: no Metal device on this host' % name)
        elif result[0]:
            print('ok   %s: %s' % (name, result[1]))
        else:
            bad.append(name)
            print('FAIL %s: %s' % (name, result[1]))

    plain = [case_good, case_refused, case_broken, case_void]
    slow = [case_deadlock, case_killed_harness]
    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
        futures = [(f.__name__, pool.submit(f)) for f in plain + slow]
        if real:
            futures.append(('the real piano-gpubench over the fake pad', pool.submit(case_real, real)))
        for name, future in futures:
            report(name, future.result())
    print('TEST %s: %d bad case(s)' % ('FAIL' if bad else 'PASS', len(bad)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
