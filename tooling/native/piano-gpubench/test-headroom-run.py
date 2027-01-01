#!/usr/bin/env python3
"""Host test of tooling/native/mem-headroom-run.sh over the fake pad (fakepad.py beside this file: a shim for every command the
runner reads on a tablet, and its piano-anonhog).

  test-headroom-run.py            every case; the real-binary cases need a Metal device and are SKIPped without one

Cases: a good pad passes every check: the hogs' bytes raise the level 0 -> 1 -> 3, the warn and the critical reading are recorded
with the hog's bytes, the classes are seen in order from the 2 s readings, the texture is read empty inside the window and the
level is 0 again; a level that jumps to 3 at one reading is both readings; a refused climb fails only the target and records its
ceiling in bytes; a pad with every defect fails exactly the checks the defects break; a level the hogs never raise is FAIL naming
the last reading; a background step seen before the cache step, or no cache reclaim, fails class-order; a texture emptied only
after the window fails purgeable-empty naming it; no hog (a missing path, the runner's default path, which in a checkout is the
source directory, or one that cannot start) or a hog already running is NA, never FAIL; a wire allocator that ignores SIGTERM is a deadlock; a harness
killed during the climb is cleaned up (the hog leaves by itself, and one that can neither see its parent nor hear its alarm is
ended by the session's timer, the climb by its own timer, nothing left running); no ledger and an old binary are VOID; steps.csv
is whole. With a Metal device the real piano-gpubench runs the whole session over the fake pad: only the two purgeable checks
can fail, each exactly when this host left its texture alone (the fake pad presses on nothing, but a host may empty a volatile
texture by itself). Exit 0 when every case behaves; prints one line a case."""
import concurrent.futures
import fcntl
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
SHIMS = ('sysctl', 'vm_stat', 'pgrep', 'log', 'piano-gpubench', 'piano-anonhog')
# The fake kernel parks a connection 10 s after its last call at the normal level (matching the real kernel; --quiet-s 14 is
# longer than the rule): the runner writes the working set every 3 s of the climb, so nothing is parked before the level. The
# step delay is 3 s (the runner's own default) so SIGUSR1 for the hold always lands before the next step under host load. The
# fake hog's step is 128 MiB a second and each stage of the climb has --level-s 45 (enough headroom for the 16-step jump to
# critical and for the 6 s warn dwell plus the second hog's climb under host load): the first reading of level 1 comes while the
# first hog holds under the critical threshold (1024 MiB is warning, 2048 MiB critical in the fake).
FAST = ['--quiet-s', '14', '--level-s', '45', '--purgeable-s', '8', '--ledger-wait', '0.3', '--step-delay', '3', '--wire-max-gb', '0.25',
        '--hog-step-mib', '128']
GOOD = ['--max-gb', '4', '--target-gb', '2', '--hold-at-gb', '2']
EVERY_DEFECT = ('no-park,no-background,no-reclaimed,level-stuck,purge-stuck,callfailed,no-shortage,wired-stays,ws-restart')
BROKEN_FAILS = {'parked', 'resume', 'warn-level', 'critical-level', 'reclaimed', 'class-order', 'purgeable-empty', 'shortage',
                'handlers', 'shortage-reclaimed', 'purgeable-shortage', 'wired-back', 'windowserver'}   # checks (no phase in a name)
D_CHECKS = ('warn-level', 'critical-level', 'reclaimed', 'class-order', 'level-back', 'jetsam')   # phase d's checks; e's purgeable-empty follows
SAMPLES = ['idle', 'step-1', 'step-2', 'step-3', 'step-4', 'climb-hold', 'climb-quiet', 'climb-resume', 'd-pre-warn', 'd-warn',
           'd-critical', 'd-after-critical', 'f-pre', 'f-post', 'release']


class Pad:
    def __init__(self, variant, quiet=10.0, alloc_out='', wire_out=''):
        self.root = tempfile.mkdtemp(prefix='headroom-pad-')
        self.shim = os.path.join(self.root, 'shim')
        os.mkdir(self.shim)
        for name in SHIMS:
            shutil.copy(os.path.join(HERE, 'fakepad.py'), os.path.join(self.shim, name))
            os.chmod(os.path.join(self.shim, name), 0o755)
        self.bin = os.path.join(self.shim, 'piano-gpubench')
        self.hog = os.path.join(self.shim, 'piano-anonhog')
        self.state = os.path.join(self.root, 'state.json')
        self.out = os.path.join(self.root, 'out')
        with open(self.state, 'w') as f:
            json.dump(dict(fakepad.BASE, variant=variant, quiet_s=quiet, alloc_out=alloc_out, wire_out=wire_out), f)

    def read(self):
        with open(self.state) as f:
            fcntl.flock(f, fcntl.LOCK_SH)   # the fake rewrites the file under its lock (the hog every 50 ms): read under it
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


def run(pad, bin_, args, timeout=420, extra=None, hog=True):
    """The runner over the pad. hog True: the pad's own piano-anonhog; a string: that path; None: the runner's default path."""
    cmd = ['bash', RUNNER, '--bin', bin_, '--out', pad.out] + args
    if hog is True:
        cmd += ['--anonhog', pad.hog]
    elif hog:
        cmd += ['--anonhog', hog]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=pad.env(extra))


def parse(r):
    """(check -> verdict, the final line's words, the final line, check -> detail)."""
    checks, details = {}, {}
    for m in re.finditer(r'^HEADROOM_CHECK phase=(\S+) check=(\S+) verdict=(\S+) detail="(.*)"$', r.stdout, re.M):
        checks[m.group(2)] = m.group(3)
        details[m.group(2)] = m.group(4)
    lasts = [l for l in r.stdout.splitlines() if re.match(r'^HEADROOM (PASS|FAIL|VOID) ', l)]
    final = {}
    if lasts:
        words = shlex.split(lasts[-1])
        final = {'verdict': words[1]}
        for w in words[2:]:
            if '=' in w:
                k, v = w.split('=', 1)
                final[k] = v
    return checks, final, (lasts[-1] if lasts else '(no final line: %r)' % r.stdout[-300:]), details


def not_pass(checks):
    return {k: v for k, v in checks.items() if v != 'PASS'}


def csv_rows(out):
    with open(os.path.join(out, 'steps.csv')) as f:
        return [l.split(',') for l in f.read().splitlines()]


def csv_ok(pad):
    rows = csv_rows(pad.out)
    tags = [r[2] for r in rows[1:] if r[23] == 'sample']
    return (len({len(r) for r in rows}) == 1 and len(rows[0]) == 25 and rows[0][23] == 'verdict'
            and all(t in tags for t in SAMPLES) and sum(t.startswith('d-climb-') for t in tags) >= 2), \
        'rows=%d columns=%s samples=%d' % (len(rows), len(rows[0]), len(tags))


def fast(level_s='20'):
    """FAST with another --level-s."""
    at = FAST.index('--level-s')
    return FAST[:at + 1] + [level_s] + FAST[at + 2:]


def level_reading(detail):
    """(level, +s, hog bytes) of a warn-level or critical-level PASS detail; None when it does not read so."""
    m = re.search(r'level (\d+) at \+(\d+) s with the hogs? holding (\d+) B', detail)
    return (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else None


def case_good():
    pad = Pad('good')
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line, detail = parse(r)
    st = pad.read()
    notes = pad.text('verdict.txt')
    whole, csv_detail = csv_ok(pad)
    warn, crit = level_reading(detail.get('warn-level', '')), level_reading(detail.get('critical-level', ''))
    events = [e[1] for e in st['events']]   # the level changes the kernel made: warning, critical, normal again
    ok = (r.returncode == 0 and final.get('verdict') == 'PASS' and not not_pass(checks) and final.get('failed') == ''
          and final.get('ceiling_bytes') == str(4 * GIB) and final.get('reached_step') == '2' and final.get('step_at_10g') == '0'
          and final.get('refused_memory_at_target') == '0' and whole and pad.cleared() and st['hogs'] == {}
          and events == [1, 3, 0] and bool(warn and crit) and warn[0] == 1 and crit[0] == 3
          and crit[1] > warn[1] and crit[2] > warn[2] > 0 and 'CACHE first' in detail.get('class-order', '')
          and 'read inside the window' in detail.get('purgeable-empty', '')
          and notes.count('HEADROOM_LEVEL event=warn ') == 1 and notes.count('HEADROOM_LEVEL event=critical ') == 1
          and 'what=second-hog' in notes and 'hog1="ANONHOG_END rc=2"' in notes and 'hog2="ANONHOG_END rc=2"' in notes
          and '1 memorystatus lines' in detail.get('jetsam', ''))
    return ok, 'rc=%d %s checks=%d events=%s warn=%s critical=%s csv %s' % (
        r.returncode, line[:110], len(checks), events, warn, crit, csv_detail)


def case_jump():
    """The kernel goes from normal straight to critical: the first reading is the warn and the critical reading at once."""
    pad = Pad('level-jump')
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line, detail = parse(r)
    st = pad.read()
    notes = pad.text('verdict.txt')
    warn, crit = level_reading(detail.get('warn-level', '')), level_reading(detail.get('critical-level', ''))
    ok = (r.returncode == 0 and not not_pass(checks) and [e[1] for e in st['events']] == [3, 0] and bool(warn and crit)
          and warn == crit and warn[0] == 3 and 'what=second-hog' not in notes and not os.path.exists(os.path.join(pad.out, 'hog2.txt'))
          and pad.cleared())
    return ok, 'rc=%d not pass: %s warn=%s critical=%s' % (r.returncode, sorted(not_pass(checks).items()), warn, crit)


def case_refused():
    pad = Pad('refused')
    r = run(pad, pad.bin, FAST + ['--max-gb', '4', '--target-gb', '4', '--hold-at-gb', '0'])
    checks, final, line, _ = parse(r)
    ok = (r.returncode == 1 and final.get('verdict') == 'FAIL' and not_pass(checks) == {'target': 'FAIL', 'refused-memory': 'NA'}
          and final.get('failed') == 'target' and final.get('ceiling_bytes') == str(2 * GIB)
          and final.get('reached_step') == '0' and final.get('refused_step') == '3' and pad.cleared())
    return ok, 'rc=%d %s' % (r.returncode, line[:150])


def case_broken():
    pad = Pad(EVERY_DEFECT)
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line, detail = parse(r)
    failed = {k: v for k, v in not_pass(checks).items() if v == 'FAIL'}
    left = [] if pad.cleared() else pad.leftovers()
    ok = (r.returncode == 1 and final.get('verdict') == 'FAIL' and set(failed) == BROKEN_FAILS
          and not_pass(checks).get('wired') == 'NA' and not_pass(checks).get('level-back') == 'NA'
          and 'level 0 at the last reading' in detail.get('warn-level', '') and not left)
    return ok, 'rc=%d not pass: %s leftovers: %s' % (r.returncode, sorted(not_pass(checks).items()), [l[:160] for l in left])


def case_level_stuck():
    """The hogs never raise the level: --level-s is the ceiling and the FAIL names the last reading; nothing of d passes."""
    pad = Pad('level-stuck')
    r = run(pad, pad.bin, fast('5') + GOOD)
    checks, final, line, detail = parse(r)
    np = not_pass(checks)
    ok = (r.returncode == 1 and final.get('verdict') == 'FAIL'
          and np == {'warn-level': 'FAIL', 'critical-level': 'FAIL', 'reclaimed': 'FAIL', 'class-order': 'FAIL', 'level-back': 'NA',
                     'purgeable-empty': 'FAIL'}
          and final.get('failed') == 'warn-level critical-level reclaimed class-order purgeable-empty'
          and 'level 0 at the last reading' in detail.get('warn-level', '') and 'level 0 at the last reading' in detail.get('critical-level', '')
          and '--level-s' in detail.get('warn-level', '') and pad.cleared() and pad.read()['hogs'] == {})
    return ok, 'rc=%d warn: %s | critical: %s' % (r.returncode, detail.get('warn-level', '')[:150], detail.get('critical-level', '')[:110])


def case_order_late():
    """The background step is seen first: the cache step purges only 4 s after the level."""
    pad = Pad('cache-late')
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line, detail = parse(r)
    ok = (r.returncode == 1 and not_pass(checks) == {'class-order': 'FAIL'} and final.get('failed') == 'class-order'
          and 'BACKGROUND parked rose +' in detail.get('class-order', '') and 'before CACHE reclaimed rose +' in detail.get('class-order', '')
          and pad.cleared())
    return ok, 'rc=%d class-order: %s' % (r.returncode, detail.get('class-order', '')[:200])


def case_order_none():
    """Nothing is reclaimed: the background step's park has no cache reclaim before it."""
    pad = Pad('no-reclaimed')
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line, detail = parse(r)
    ok = (r.returncode == 1 and set(not_pass(checks)) == {'class-order', 'reclaimed', 'purgeable-empty', 'shortage-reclaimed', 'purgeable-shortage'}
          and 'before any CACHE reclaim' in detail.get('class-order', '') and pad.cleared())
    return ok, 'rc=%d class-order: %s' % (r.returncode, detail.get('class-order', '')[:200])


def case_purge_after():
    """The texture is taken only when the level is 0 again, after the window: purgeable-empty is FAIL and names it."""
    pad = Pad('purge-on-release')
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line, detail = parse(r)
    ok = (r.returncode == 1 and not_pass(checks) == {'purgeable-empty': 'FAIL'}
          and 'state=empty read after the window' in detail.get('purgeable-empty', '') and pad.cleared())
    return ok, 'rc=%d not pass: %s purgeable-empty: %s' % (r.returncode, sorted(not_pass(checks).items()), detail.get('purgeable-empty', '')[:170])


def no_hog_case(hog, why, extra=None, exact=True):
    """The session without a climb: d's checks and e's texture are NA with the reason; the rest runs and passes (exact: nothing
    else is not PASS; a kernel without the pressure OIDs has phase f's counters NA as well)."""
    pad = Pad('good')
    r = run(pad, pad.bin, FAST + GOOD, hog=hog, extra=extra)
    checks, final, line, detail = parse(r)
    wanted = set(D_CHECKS) | {'purgeable-empty'}
    ok = (r.returncode == 0 and final.get('verdict') == 'PASS' and 'FAIL' not in not_pass(checks).values()
          and (not exact or set(not_pass(checks)) == wanted)
          and all(checks.get(c) == 'NA' and why in detail.get(c, '') for c in wanted)
          and 'HEADROOM_LEVEL t=' not in r.stdout and pad.cleared())
    return ok, 'rc=%d %s warn-level: %s' % (r.returncode, line[:90], detail.get('warn-level', '')[:130])


def case_no_hog():
    return no_hog_case(os.path.join(tempfile.mkdtemp(prefix='headroom-nohog-'), 'no-hog'), 'no piano-anonhog')


def case_default_hog():
    """The runner's default path: in a checkout tooling/native/piano-anonhog is the source directory, not a hog."""
    return no_hog_case(None, 'no piano-anonhog')


def case_dead_hog():
    """The hog is there and cannot run (it prints nothing and leaves): NA with the reason, never FAIL."""
    root = tempfile.mkdtemp(prefix='headroom-deadhog-')
    hog = os.path.join(root, 'piano-anonhog')
    with open(hog, 'w') as f:
        f.write('#!/bin/sh\nexit 1\n')
    os.chmod(hog, 0o755)
    return no_hog_case(hog, 'did not start')


def case_no_level():
    """A kernel without machdep.piano_vm_pressure_level: the climb's readings cannot be made, so d is NA before any hog runs."""
    return no_hog_case(True, 'no machdep.piano_vm_pressure_level', extra={'FAKEPAD_NO_LEVEL': '1'}, exact=False)


def case_hog_running():
    """A piano-anonhog already runs on the pad: d is NA with the reason (the climb would not be this session's)."""
    pad = Pad('good')
    foreign = subprocess.Popen([pad.hog, '--step-mib', '256', '--cap-mib', '1', '--hold-seconds', '120', '--max-seconds', '200'],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=pad.env())
    try:
        deadline = time.time() + 30
        while time.time() < deadline and not pad.read()['hogs']:
            time.sleep(0.1)
        r = run(pad, pad.bin, FAST + GOOD)
    finally:
        foreign.kill()
        foreign.wait()
    checks, final, line, detail = parse(r)
    wanted = set(D_CHECKS) | {'purgeable-empty'}
    ok = (r.returncode == 0 and final.get('verdict') == 'PASS' and set(not_pass(checks)) == wanted
          and all(checks.get(c) == 'NA' and 'already runs' in detail.get(c, '') for c in wanted)
          and not os.path.exists(os.path.join(pad.out, 'hog.txt')) and pad.cleared())
    return ok, 'rc=%d %s warn-level: %s' % (r.returncode, line[:90], detail.get('warn-level', '')[:120])


def case_deadlock():
    pad = Pad('deadlock')
    r = run(pad, pad.bin, FAST + GOOD, timeout=600)
    checks, final, line, _ = parse(r)
    ok = (r.returncode == 1 and not_pass(checks) == {'no-deadlock': 'FAIL'} and 'what=killed name=wire' in r.stdout
          and pad.cleared())
    return ok, 'rc=%d %s' % (r.returncode, line[:150])

def killed_harness(pad, cleared=90):
    """The harness runs until its first hog holds a byte, then it is SIGKILLed (as a jetsam kill would end it): what is left of
    the pad must go by the tools' own rules and the session's timers. (ok, how the hog ended, the hog's ms at its end)"""
    proc = subprocess.Popen(['bash', RUNNER, '--bin', pad.bin, '--out', pad.out, '--anonhog', pad.hog] + fast('4') + GOOD
                            + ['--budget-s', '70'],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=pad.env())
    try:
        hog = False
        deadline = time.time() + 90
        while time.time() < deadline:
            if any(pad.read()['hogs'].values()):
                hog = True
                break
            time.sleep(0.2)
        if not hog:
            return False, 'the hog never held a byte', 0
        proc.kill()
        proc.wait()
        if not pad.cleared(cleared):
            return False, 'leftovers: %s' % [l[:160] for l in pad.leftovers()], 0
        text = pad.text('hog.txt')
        end = re.search(r'^ANONHOG_END rc=(\d+)', text, re.M)
        ms = re.search(r'^ANONHOG (?:term|orphan|timeout) bytes=\d+ ms=(\d+)$', text, re.M)
        return True, 'rc=%s' % (end.group(1) if end else 'none'), int(ms.group(1)) if ms else 0
    finally:
        if proc.poll() is None:
            proc.kill()


def case_hog_timer():
    """The harness is SIGKILLed while the first hog climbs. A hog that sees its parent leaves at once (the tool's own rule,
    rc 5); one that can neither see its parent nor hear its alarm is ended by the session's own timer (hog-blind: its alarm would
    be 2 x --level-s + 30 = 38 s here, the timer 58 s); the climb by its --budget-s timer; nothing is left running."""
    quick = Pad('good')
    ok1, how1, ms1 = killed_harness(quick)
    blind = Pad('hog-blind')
    ok2, how2, ms2 = killed_harness(blind)
    ok = ok1 and ok2 and how1 == 'rc=5' and ms1 < 20000 and how2 == 'rc=2' and ms2 >= 45000
    return ok, 'seeing its parent: %s at %s ms; blind: %s at %s ms' % (how1, ms1, how2, ms2)


def case_void():
    pad = Pad('no-ledger')
    r = run(pad, pad.bin, FAST + GOOD)
    checks, final, line, _ = parse(r)
    ok = r.returncode == 2 and final.get('verdict') == 'VOID' and checks.get('ledger') == 'NA'
    old = Pad('good')
    r2 = run(old, old.bin, FAST + GOOD, extra={'FAKEPAD_OLD': '1'})
    ok = ok and r2.returncode == 2 and 'HEADROOM VOID' in r2.stdout and 'no --alloc-climb' in r2.stdout
    none = Pad('good')
    r3 = run(none, os.path.join(none.root, 'missing'), FAST)
    r4 = run(Pad('good'), pad.bin, ['--bogus'])
    r5 = subprocess.run(['bash', RUNNER, '--help'], capture_output=True, text=True)
    r6 = run(Pad('good'), pad.bin, ['--level-s', '0'])
    r7 = run(Pad('good'), pad.bin, ['--hog-step-mib', '0'])
    ok = (ok and r3.returncode == 2 and 'no executable' in r3.stdout + r3.stderr and r4.returncode == 2
          and 'unknown argument' in r4.stderr and r5.returncode == 0 and 'mem-headroom-run.sh' in r5.stdout
          and '--anonhog PATH' in r5.stdout and 'ONE real-pressure climb' in r5.stdout
          and r6.returncode == 2 and 'above 0' in r6.stderr and r7.returncode == 2 and 'above 0' in r7.stderr)
    return ok, 'no ledger: rc=%d %s; old binary: rc=%d; no bin: rc=%d; bad argument: rc=%d; help: rc=%d; level-s 0: rc=%d; step 0: rc=%d' % (
        r.returncode, line[:60], r2.returncode, r3.returncode, r4.returncode, r5.returncode, r6.returncode, r7.returncode)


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


def texture_verdicts(out, detail):
    """The verdicts the two purgeable checks must have, from the states the binary recorded for its real textures. They are the
    host's doing, not the fake pad's: hosted runners emptied the first one inside the window (runs 52507659497, 52689647259)."""
    def emptied(name):
        with open(os.path.join(out, name)) as f:
            states = re.findall(r'^GPUBENCH_PURGEABLE state=(\w+) wait_s=', f.read(), re.M)
        return states[-1:] == ['empty']
    first = detail.get('purgeable-empty', '')
    inside = emptied('purgeable.txt') and 'state=empty' in first and 'read inside the window' in first
    if not inside and 'read after the window' not in first:
        return None
    return {'purgeable-empty': 'PASS' if inside else 'FAIL',
            'purgeable-shortage': 'PASS' if emptied('purgeable-wire.txt') else 'FAIL'}


def case_texture_verdicts():
    """texture_verdicts on the runner's own lines, on this Mac's, and on a verdict that contradicts the record."""
    line = 'GPUBENCH_PURGEABLE state=%s wait_s=5.4 polls=6'
    inside, after = line % 'empty' + '; read inside the window at +2 s; refilled', 'state=%s read after the window (the hogs were'
    got = []
    for first, second, detail in (('empty', 'volatile', inside), ('volatile', 'volatile', after % 'volatile'), ('empty', 'empty', after % 'empty'),
                                  ('volatile', 'volatile', inside)):
        with tempfile.TemporaryDirectory(prefix='headroom-lines-') as out:
            for name, state in (('purgeable.txt', first), ('purgeable-wire.txt', second)):
                with open(os.path.join(out, name), 'w') as f:
                    f.write('GPUBENCH_PURGEABLE phase=marked bytes=1 state=volatile tries=1\n%s\n' % (line % state))
            found = texture_verdicts(out, {'purgeable-empty': detail})
            got.append(found and (found['purgeable-empty'], found['purgeable-shortage']))
    return got == [('PASS', 'FAIL'), ('FAIL', 'FAIL'), ('FAIL', 'PASS'), None], str(got)


def case_real(bin_):
    out = tempfile.mkdtemp(prefix='headroom-real-')
    pad = Pad('good', quiet=10.0, alloc_out=os.path.join(out, 'allocator.txt'), wire_out=os.path.join(out, 'wire.txt'))
    args = (['--step-gb', '0.25', '--max-gb', '1', '--target-gb', '0.5', '--hold-at-gb', '0.5', '--quiet-s', '14',
             '--level-s', '45', '--purgeable-s', '6', '--wire-max-gb', '0.25', '--ledger-wait', '0.5', '--step-delay', '3',
             '--hog-step-mib', '256'])
    r = subprocess.run(['bash', RUNNER, '--bin', bin_, '--out', out, '--anonhog', pad.hog] + args, capture_output=True, text=True,
                       timeout=600, env=pad.env())   # the real binary writes into `out`: the fake reads its files from there
    checks, final, line, detail = parse(r)
    textures = texture_verdicts(out, detail)
    refilled = []   # an emptied texture is this host's doing only when the GPU then filled it and read it back
    for name in ('purgeable.txt', 'purgeable-wire.txt'):
        with open(os.path.join(out, name)) as f:
            text = f.read()
        refilled.append('GPUBENCH_PURGEABLE state=empty' not in text or 'GPUBENCH_PURGEABLE refill=ok read=ok' in text)
    ok = (textures is not None and all(refilled) and {k: checks.get(k) for k in textures} == textures
          and not_pass(checks) == not_pass(textures)
          and (r.returncode, final.get('verdict')) == ((1, 'FAIL') if not_pass(textures) else (0, 'PASS'))
          and final.get('ceiling_bytes') == str(GIB) and final.get('reached_step') == '2')
    return ok, 'rc=%d not pass: %s purgeable-empty: %s %s' % (r.returncode, sorted(not_pass(checks).items()),
                                                            detail.get('purgeable-empty', '')[:110], line[:90])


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

    plain = [case_good, case_jump, case_refused, case_broken, case_level_stuck, case_order_late, case_order_none, case_purge_after,
             case_no_hog, case_default_hog, case_dead_hog, case_no_level, case_hog_running, case_void,
             case_texture_verdicts]
    slow = [case_deadlock, case_hog_timer]
    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
        futures = [(f.__name__, pool.submit(f)) for f in plain + slow]
        if real:
            futures.append(('the real piano-gpubench over the fake pad', pool.submit(case_real, real)))
        results = [(name, future.result()) for name, future in futures]
    # The cases go by seconds. Six at a time on a busy three-core runner come out of step, so a failed one runs once more by itself:
    # a real fault fails there as well.
    alone = {f.__name__: f for f in plain + slow}
    for name, result in results:
        if result is not None and not result[0] and name in alone:
            print('once more, by itself: %s: %s' % (name, result[1]))
            result = alone[name]()
        report(name, result)
    print('TEST %s: %d bad case(s)' % ('FAIL' if bad else 'PASS', len(bad)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())