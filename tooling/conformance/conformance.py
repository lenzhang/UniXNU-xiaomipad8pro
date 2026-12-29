#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Conformance by comparison: run one test suite with one case list on the oracle Mac and on a tablet, diff, triage.

    conformance.py run    --suite SUITE.json --target mac|padN --run-dir DIR --bin-root DIR [--cases FILE] [--filter GLOB]...
    conformance.py report --oracle DIR --run DIR [--expectations FILE] [--out DIR]
    conformance.py triage --suite SUITE.json --target padN --run-dir DIR --oracle DIR --bin-root DIR [--per-group N]
    conformance.py status --run-dir DIR

The same binary and the same case list run on the Mac (Apple GPU: the oracle) and on the tablet (our userland Metal driver and
GPU kext). A case that passes on the Mac and fails, crashes, hangs or differs in pixels on the tablet is a defect of ours or a
capability we answer differently; report classifies and groups them and checks them against a known-defects expectation file,
so a later run shows only NEW differences and FIXED ones (exit status 3 when there are NEW ones).

Both targets run padside.sh: locally for the Mac, through the ssh wrapper (CONFORMANCE_SSH, default /tmp/pssh.sh, called as
WRAPPER PAD CMD) for a tablet. Shards run out of process with a no-output-growth watchdog per case and a shard limit; after a
crash or a hang the in-progress case is recorded as the culprit and the run resumes after it. Every shard keeps the GPU kext's
counters before and after (machdep.piano_gpu_recovery / _state / _refusals), the GUI processes' pids, a crash report of the
suite program, and (tablet) the unified log's driver lines of its window. Results are appended per shard (results.jsonl), so
an interrupted run continues with --resume semantics by default (cases already recorded are not run again).

Tablet discipline (enforced here): the run takes the pad lock /tmp/padN.lock (a directory on this host, owner file with the
PID), never breaks a held lock, waits while a pipeline tmux session (autogo* rerun* chain-* c1f*) exists, releases the lock
after --max-hold-min and takes it again after --hold-gap-s, and stops (resumable) after --max-wait-min of waiting. It stops at
once when the tablet's WindowServer, Dock or Finder pid changes or a WindowServer crash report appears (GUI-DOWN: the most
valuable finding, never rebooted from here).
"""
import argparse
import collections
import datetime as dt
import fnmatch
import hashlib
import importlib
import io
import json
import os
import re
import shlex
import signal
import subprocess
import sys
import tarfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
PADSIDE = HERE / 'padside.sh'
DEFAULT_PAD_ROOT = os.environ.get('CONFORMANCE_PAD_ROOT', '/private/var/tmp/conformance-1223')
DEFAULT_SSH = os.environ.get('CONFORMANCE_SSH', '/tmp/pssh.sh')
LOCK_DIR = os.environ.get('CONFORMANCE_LOCK_DIR', '/tmp')
# --gui-session: the shard runs as the console user inside the GUI session (an ssh login has no window-server bootstrap; ANGLE's
# test windows and piglit's GLUT windows need one). sudo -S reads the secret from stdin (nothing else in the shard reads stdin:
# the case file is put first by a plain call), launchctl asuser enters the console user's bootstrap, sudo -u drops root again.
GUI_WRAP = os.environ.get('CONFORMANCE_GUI_WRAP') or (
    "sudo -S -p '' /bin/sh -c 'u=$(/usr/bin/stat -f %u /dev/console); [ \"$u\" -ge 501 ] || "
    "{ echo \"PADSIDE-ERROR no console user (uid $u)\"; exit 64; }; "
    "exec /bin/launchctl asuser \"$u\" /usr/bin/sudo -n -H -u \"#$u\" -- \"$@\"' gui")
BUSY_SESSIONS = ('autogo', 'rerun', 'chain-', 'c1f')
DEFECT_CLASSES = ('regress', 'crash', 'timeout', 'pixel', 'capability', 'overclaim')
INFO_CLASSES = ('device-better', 'absent-device', 'absent-oracle', 'oracle-bad', 'not-run')
GPU_EVENT_KEY = re.compile(r'fault|recover|lost|hang|refus|reset|terminat', re.I)


def now_iso():
    return dt.datetime.now().strftime('%Y-%m-%d %H:%M:%S')


def log(msg):
    print(f'[{now_iso()}] {msg}', flush=True)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


# ----------------------------------------------------------------------------------------------------------------------------
# Suites


class Suite:
    """A suite spec (JSON) plus the parser of its kind: gtest, deqp, percase (piglit-like commands) or matrix (ours)."""

    def __init__(self, spec, path=None):
        self.spec = spec
        self.path = path
        self.name = spec['name']
        self.direct = importlib.import_module('direct-metal.ledger') if self.name == 'direct-metal' else None
        self.kind = spec['kind']
        if self.kind not in ('gtest', 'deqp', 'percase', 'matrix'):
            raise ValueError(f'unknown suite kind {self.kind}')
        self.bundle = spec['bundle']
        self.program = spec['program']
        self.list_args = spec.get('list_args', [])
        self.list_file = spec.get('list_file')
        self.run_args = spec.get('run_args', [])
        self.env = spec.get('env', {})
        self.normalize_rules = [(re.compile(a), b) for a, b in spec.get('normalize', [])]
        self.group_depth = int(spec.get('group_depth', 1))
        self.shard_size = int(spec.get('shard_size', 100))
        self.case_timeout = int(spec.get('case_timeout', 60))
        self.shard_timeout = int(spec.get('shard_timeout', 0))
        self.log_process = spec.get('log_process', Path(self.program).name)
        self.percase_rules = spec.get('percase', {})
        self.tolerance = spec.get('tolerance', {})
        self.adapter_rx = re.compile(spec['adapter_from_list']) if spec.get('adapter_from_list') else None
        self.skip_rx = re.compile(spec['skip_marker']) if spec.get('skip_marker') else None
        # param_index N: a parameterized gtest instance is named by its first N normalized parameter characters and its
        # gtest index (its position in the list under SUITE.TEST): Dawn shortens long parameter names at a point that
        # depends on the adapter name's length, so the full name is not comparable between two GPUs (N below every cut)
        self.param_index = spec.get('param_index') or 0
        if type(self.param_index) is not int or self.param_index < 0:
            raise SystemExit(f'{self.name}: param_index must be a character count')
        self.index_of = {}

    def learn_order(self, actual_names):
        """The gtest index of every listed parameterized instance (param_index specs)."""
        if self.param_index:
            seen = collections.Counter()
            for a in actual_names:
                head, slash, _ = a.partition('/')
                if slash:
                    self.index_of[a] = seen[head]
                    seen[head] += 1

    def learn_adapters(self, list_text):
        """Dawn-style names embed the adapter ("Metal_Apple_M5_Pro_..."): rules that turn every listed adapter into GPU."""
        names = []
        if self.adapter_rx:
            for m in self.adapter_rx.finditer(list_text):
                san = re.sub(r'[^A-Za-z0-9]', '_', m.group(1))
                if san not in names:
                    names.append(san)
            for san in sorted(names, key=len, reverse=True):
                self.normalize_rules.insert(0, (re.compile(r'/([A-Za-z0-9]+)_' + re.escape(san) + r'(?=_|$)'), r'/\1_GPU'))
        return names

    @classmethod
    def load(cls, path):
        with open(path) as f:
            return cls(json.load(f), path)

    def mode(self):
        return 'percase' if self.kind == 'percase' else 'batch'

    def norm(self, actual):
        n = actual
        for rx, rep in self.normalize_rules:
            n = rx.sub(rep, n)
        if self.param_index and actual in self.index_of:
            head, _, param = n.partition('/')
            n = f'{head}/{param[:self.param_index]}#{self.index_of[actual]}'
        return n

    def group(self, norm):
        if self.kind == 'gtest':
            suite, _, test = norm.partition('.')
            parts = [suite] + [p for p in re.split(r'[./]', test) if p][: max(0, self.group_depth - 1)]
            return '.'.join(parts)
        parts = re.split(r'[./@]', norm)   # piglit: spec@ext@test
        return '.'.join(parts[: self.group_depth])

    # -- listing
    def parse_list(self, text):
        if self.kind == 'gtest':
            return parse_gtest_list(text)
        if self.kind == 'deqp':
            return [ln[6:].strip() for ln in text.splitlines() if ln.startswith('TEST: ')]
        if self.kind == 'matrix':
            return [ln.split()[1] for ln in text.splitlines() if ln.startswith('@@LIST ')]
        # percase: NAME<TAB>ARGS lines
        return [ln.split('\t', 1)[0] for ln in text.splitlines() if '\t' in ln and not ln.startswith('#')]

    def percase_lines(self, bin_root):
        """percase suites list their cases in a file of the bundle (NAME<TAB>ARGS); returns {name: line}."""
        path = Path(bin_root) / self.bundle / self.list_file
        out = {}
        for ln in path.read_text().splitlines():
            if '\t' in ln and not ln.startswith('#'):
                out[ln.split('\t', 1)[0]] = ln
        return out

    # -- results: {actual: dict(status, ms, detail, ...)}, culprit (the case in progress when the process ended)
    def parse_run(self, files, cases=None, meta=None):
        if self.direct:
            name, = cases
            result = self.direct.shard_result(name, files.get('out', b''), meta)
            culprit = name if result['status'] in ('crash', 'timeout') else None
            return {name: result}, culprit, []
        out = files.get('out', b'').decode('utf-8', 'replace')
        if self.kind == 'gtest':
            return parse_gtest_run(out, self.skip_rx)
        if self.kind == 'deqp':
            qpa = files.get('qpa')
            if qpa:
                return parse_qpa(qpa.decode('utf-8', 'replace'))
            return parse_deqp_stdout(out)
        if self.kind == 'matrix':
            return parse_matrix_run(out)
        return parse_percase_run(out, self.percase_rules)


def parse_gtest_list(text):
    cases, suite = [], None
    for ln in text.splitlines():
        if not ln.strip():
            continue
        m = re.match(r'^([A-Za-z_][\w/-]*)\.\s*(#.*)?$', ln)   # ANGLE's dEQP suites: "dEQP-GLES2.
        if m:
            suite = m.group(1)
            continue
        m = re.match(r'^  ([A-Za-z0-9_]\S*?)\s*(#.*)?$', ln)   # ANGLE has tests named "2DArraySubImage"
        if m and suite:
            if not (suite.startswith('DISABLED_') or '/DISABLED_' in suite or m.group(1).startswith('DISABLED_')):
                cases.append(f'{suite}.{m.group(1)}')   # gtest skips DISABLED_ tests unless asked
        else:
            suite = None
    return cases


GTEST_RUN = re.compile(r'^\[ RUN      \] (\S+)')
# Parameterized FAILED lines carry ", where GetParam() = ..." between the name and the time.
GTEST_END = re.compile(r'^\[\s+(OK|FAILED|SKIPPED)\s+\] ([^\s,]+)(?:,.*?)?(?: \((\d+) ms\))?$')


def parse_gtest_run(out, skip_rx=None):
    """gtest output -> {case: result}; SKIP_RX: a line before "[ OK ]" that turns the pass into a skip (ANGLE's dEQP
    wrapper reports a dEQP NotSupported as OK after "Not supported! ...")"""
    res, cur, detail = {}, None, []
    for ln in out.splitlines():
        if ln.startswith('[==========]') and ' ran' in ln:
            break
        m = GTEST_RUN.match(ln)
        if m:
            cur, detail = m.group(1), []
            continue
        m = GTEST_END.match(ln)
        if m and cur and m.group(2) == cur:
            st = {'OK': 'pass', 'FAILED': 'fail', 'SKIPPED': 'skip'}[m.group(1)]
            if st == 'pass' and skip_rx and any(skip_rx.search(d) for d in detail):
                st = 'skip'
            res[cur] = {'status': st, 'ms': int(m.group(3) or 0), 'detail': '\n'.join(detail[:12])}
            cur = None
            continue
        if cur and ln.strip() and len(detail) < 40:
            detail.append(ln.strip()[:400])
    return res, cur, detail


QPA_STATUS = {'Pass': 'pass', 'Fail': 'fail', 'NotSupported': 'skip', 'QualityWarning': 'pass', 'CompatibilityWarning': 'pass',
              'InternalError': 'fail', 'ResourceError': 'fail', 'Crash': 'crash', 'Timeout': 'timeout', 'Waiver': 'skip'}


def parse_qpa(text):
    res, cur, body = {}, None, []
    for ln in text.splitlines():
        if ln.startswith('#beginTestCaseResult '):
            cur, body = ln.split(' ', 1)[1].strip(), []
            continue
        if cur and (ln.startswith('#endTestCaseResult') or ln.startswith('#terminateTestCaseResult')):
            blob = '\n'.join(body)
            m = re.search(r'<Result StatusCode="(\w+)">(.*?)</Result>', blob, re.S)
            if ln.startswith('#terminateTestCaseResult'):
                code = ln.split(' ', 1)[1].strip() if ' ' in ln else 'Crash'
                res[cur] = {'status': QPA_STATUS.get(code, 'crash'), 'ms': 0, 'detail': f'terminated: {code}'}
            elif m:
                res[cur] = {'status': QPA_STATUS.get(m.group(1), 'fail'), 'ms': 0,
                            'detail': f'{m.group(1)}: {m.group(2).strip()[:400]}'}
            else:
                res[cur] = {'status': 'fail', 'ms': 0, 'detail': 'no Result element'}
            cur = None
            continue
        if cur is not None and len(body) < 4000:
            body.append(ln)
    return res, cur, []


def parse_deqp_stdout(out):
    res, cur = {}, None
    for ln in out.splitlines():
        m = re.match(r"^Test case '(.+)'\.\.", ln)
        if m:
            cur = m.group(1)
            continue
        m = re.match(r'^\s+(Pass|Fail|NotSupported|QualityWarning|CompatibilityWarning|InternalError|ResourceError|Crash|Timeout|Waiver)'
                     r'(?: \((.*)\))?', ln)
        if m and cur:
            res[cur] = {'status': QPA_STATUS[m.group(1)], 'ms': 0, 'detail': f'{m.group(1)}: {(m.group(2) or "")[:400]}'}
            cur = None
    return res, cur, []


def parse_matrix_run(out):
    res, cur = {}, None
    for ln in out.splitlines():
        if ln.startswith('@@CASE '):
            cur = ln.split(None, 1)[1].strip()
            continue
        if ln.startswith('@@RESULT '):
            head, _, det = ln.partition(' msg=')
            parts = head.split()
            name = parts[1]
            kv = dict(p.split('=', 1) for p in parts[2:] if '=' in p)
            st = {'ok': 'pass', 'unsupported': 'skip', 'error': 'fail', 'fail': 'fail'}.get(kv.get('status'), 'fail')
            res[name] = {'status': st, 'ms': int(float(kv.get('ms', 0) or 0)), 'detail': det[:400], 'hash': kv.get('hash', ''),
                         'raw': kv.get('raw', ''), 'fmt': kv.get('fmt', ''), 'w': int(kv.get('w', 0) or 0),
                         'h': int(kv.get('h', 0) or 0), 'tol': kv.get('tol', '')}
            if name == cur:
                cur = None
    return res, cur, []


def parse_percase_run(out, rules):
    res, cur, buf = {}, None, []
    for ln in out.splitlines():
        if ln.startswith('@@CASE '):
            cur, buf = ln[7:].strip(), []
            continue
        # piglit names have spaces; an END glued to output without a final newline (older padside) still counts
        m = re.search(r'@@END (.+) rc=(-?\d+) wd=(\w+)\s*$', ln)
        if m and cur == m.group(1):
            if m.start():
                buf.append(ln[:m.start()][:400])
            rc, wd = int(m.group(2)), m.group(3)
            text = '\n'.join(buf)
            pm = re.search(r'PIGLIT: \{"result": "(\w+)"', text)
            if wd != 'none':
                st = 'timeout'
            elif rc >= 128:
                st = 'crash'
            elif pm:
                st = {'pass': 'pass', 'warn': 'pass', 'fail': 'fail', 'skip': 'skip', 'crash': 'crash'}.get(pm.group(1), 'fail')
            elif rc == int(rules.get('skip_rc', 77)):
                st = 'skip'
            else:
                st = 'pass' if rc == 0 else 'fail'
            res[cur] = {'status': st, 'ms': 0, 'rc': rc, 'detail': '\n'.join([b for b in buf if b.strip()][-6:])[:600]}
            cur = None
            continue
        if cur is not None:  # (at most 64 KB per case: padside keeps the head and the tail)
            buf.append(ln[:400])
    return res, cur, []


# ----------------------------------------------------------------------------------------------------------------------------
# Targets


class Target:
    remote = False

    def __init__(self, name, root):
        self.name = name
        self.root = root

    gui_secret = None

    def padside(self, args, stdin=None, timeout=None, gui=False):
        raise NotImplementedError

    def bindir(self, suite, bin_root):
        raise NotImplementedError


class LocalTarget(Target):
    """The oracle Mac (or a self-test): padside.sh runs here; the suite runs from the local bundle folder in place."""

    def padside(self, args, stdin=None, timeout=None, gui=False):
        env = {k: v for k, v in os.environ.items() if not re.search(r'KEY|TOKEN|SECRET|PASSWORD', k)}
        p = subprocess.run(['/bin/bash', str(PADSIDE)] + args, input=stdin, capture_output=True, timeout=timeout, env=env)
        return p.returncode, p.stdout, p.stderr

    def prepare(self, suite, bin_root, extra=None):
        Path(self.root, 'runs').mkdir(parents=True, exist_ok=True)

    def bindir(self, suite, bin_root):
        return str(Path(bin_root, suite.bundle).resolve())


class SshTarget(Target):
    """A tablet through the ssh wrapper. padside.sh and the suite bundle are pushed under ROOT (checked by sha256)."""
    remote = True

    def __init__(self, name, root, wrapper=DEFAULT_SSH, gui_secret=None):
        super().__init__(name, root)
        self.wrapper = wrapper
        self.gui_secret = gui_secret

    def ssh(self, cmd, stdin=None, timeout=None):
        p = subprocess.run([self.wrapper, self.name, cmd], input=stdin, capture_output=True, timeout=timeout)
        return p.returncode, p.stdout, p.stderr

    def padside(self, args, stdin=None, timeout=None, gui=False):
        cmd = '/bin/bash ' + shlex.quote(f'{self.root}/padside.sh') + ' ' + shlex.join(args)
        if gui and self.gui_secret:
            # the secret is the only stdin of a GUI-session call (sudo -S consumes it; padside and the suite read none)
            return self.ssh(GUI_WRAP + ' ' + cmd, Path(self.gui_secret).read_bytes(), timeout)
        return self.ssh(cmd, stdin, timeout)

    def push_file(self, local, remote_path, mode='0755'):
        data = Path(local).read_bytes()
        cmd = (f'/bin/mkdir -p {shlex.quote(str(Path(remote_path).parent))} && /bin/cat > {shlex.quote(remote_path)}.new && '
               f'/bin/chmod {mode} {shlex.quote(remote_path)}.new && /bin/mv {shlex.quote(remote_path)}.new {shlex.quote(remote_path)} && '
               f'/usr/bin/shasum -a 256 {shlex.quote(remote_path)}')
        rc, out, err = self.ssh(cmd, stdin=data, timeout=300)
        if rc != 0 or hashlib.sha256(data).hexdigest() not in out.decode():
            raise RuntimeError(f'push of {local} failed: rc={rc} {err.decode()[:300]}')

    def push_dir(self, local_dir, sub):
        local_dir = Path(local_dir)
        want = {}
        for f in sorted(local_dir.rglob('*')):
            if f.is_file() and not f.name.startswith('.'):
                want['./' + f.relative_to(local_dir).as_posix()] = sha256_file(f)
        rc, out, err = self.padside(['sums', self.root, sub], timeout=600)
        have = {}
        for ln in out.decode().splitlines():
            parts = ln.split(None, 1)
            if len(parts) == 2 and len(parts[0]) == 64:
                have[parts[1]] = parts[0]
        missing = [k for k, v in want.items() if have.get(k) != v]
        if not missing:
            return 0
        log(f'push {sub}: {len(missing)} of {len(want)} files differ; sending')
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode='w', dereference=True) as tf:  # a symlink (lib.dylib -> lib.0.dylib) goes as a file
            for rel in missing:
                tf.add(str(local_dir / rel[2:]), arcname=rel[2:])
        dest = f'{self.root}/bin/{sub}'
        rc, out, err = self.ssh(f'/bin/mkdir -p {shlex.quote(dest)} && /usr/bin/tar xf - -C {shlex.quote(dest)} && echo PUSHED',
                                stdin=buf.getvalue(), timeout=3600)
        if rc != 0 or b'PUSHED' not in out:
            raise RuntimeError(f'push of {local_dir} failed rc={rc}: {err.decode()[:300]}')
        rc, out, err = self.padside(['sums', self.root, sub], timeout=600)
        have = {ln.split(None, 1)[1]: ln.split(None, 1)[0] for ln in out.decode().splitlines()
                if len(ln.split(None, 1)) == 2 and len(ln.split(None, 1)[0]) == 64}
        bad = [k for k, v in want.items() if have.get(k) != v]
        if bad:
            raise RuntimeError(f'push verify failed for {len(bad)} files, e.g. {bad[:3]}')
        return len(missing)

    def prepare(self, suite, bin_root, extra=None):
        self.push_file(PADSIDE, f'{self.root}/padside.sh')
        self.push_dir(Path(bin_root, suite.bundle), suite.bundle)
        for local, sub in (extra or []):  # a directory is mirrored into bin/SUB, a single file goes to bin/SUB/NAME
            if Path(local).is_dir():
                self.push_dir(local, sub)
            else:
                self.push_file(local, f'{self.root}/bin/{sub}/{Path(local).name}')

    def bindir(self, suite, bin_root):
        return suite.bundle


def make_target(name, root, local_root, gui_secret=None):
    if name in ('mac', 'local'):
        return LocalTarget(name, str(Path(local_root).resolve()))
    if re.fullmatch(r'pad\d', name):
        return SshTarget(name, root, gui_secret=gui_secret)
    raise SystemExit(f'unknown target {name}')


# ----------------------------------------------------------------------------------------------------------------------------
# Pad lock


class WaitTimeout(Exception):
    pass


class PadLock:
    def __init__(self, pad, purpose, max_hold_s=0, hold_gap_s=120, max_wait_s=1800, busy_check=True):
        self.path = Path(LOCK_DIR, f'{pad}.lock')
        self.purpose = purpose
        self.max_hold_s = max_hold_s
        self.hold_gap_s = hold_gap_s
        self.max_wait_s = max_wait_s
        self.busy_check = busy_check
        self.held_since = None
        self.holds = []
        self.poll_s = float(os.environ.get('CONFORMANCE_LOCK_POLL_S', '60'))

    def busy_sessions(self):
        if not self.busy_check:
            return []
        names = []
        for sock in ([], ['-L', 'gbterm']):
            try:
                p = subprocess.run(['tmux'] + sock + ['ls', '-F', '#{session_name}'], capture_output=True, timeout=20)
                names += [n for n in p.stdout.decode().split() if n.startswith(BUSY_SESSIONS)]
            except (OSError, subprocess.TimeoutExpired):
                pass
        return names

    def acquire(self):
        t0 = time.time()
        said = None
        while True:
            busy = self.busy_sessions()
            if not busy:
                try:
                    os.mkdir(self.path)
                    (self.path / 'owner').write_text(f'{self.purpose}, PID {os.getpid()}, {now_iso()}\n')
                    self.held_since = time.time()
                    log(f'lock {self.path} taken')
                    return
                except FileExistsError:
                    why = 'lock held: ' + (self.path / 'owner').read_text(errors='replace').strip()[:160] \
                        if (self.path / 'owner').exists() else 'lock held'
            else:
                why = 'pipeline session(s) ' + ' '.join(busy)
            if why != said:
                log(f'waiting: {why}')
                said = why
            if time.time() - t0 > self.max_wait_s:
                raise WaitTimeout(f'waited {int(time.time() - t0)} s: {why}')
            time.sleep(self.poll_s)

    def release(self):
        if self.held_since is None:
            return
        owner = self.path / 'owner'
        try:
            if owner.exists() and f'PID {os.getpid()},' in owner.read_text(errors='replace'):
                owner.unlink()
                os.rmdir(self.path)
        except OSError as e:
            log(f'lock release problem: {e}')
        self.holds.append((self.held_since, time.time()))
        self.held_since = None
        log(f'lock {self.path} released')

    def maybe_cycle(self):
        if self.max_hold_s and self.held_since and time.time() - self.held_since >= self.max_hold_s:
            self.release()
            log(f'hold limit reached; giving the pad back for {self.hold_gap_s} s')
            time.sleep(self.hold_gap_s)
            self.acquire()


# ----------------------------------------------------------------------------------------------------------------------------
# Run state


def parse_counters(text):
    """{counter: {key: int}} from the padside '== name' blocks."""
    out, cur = {}, None
    for ln in text.splitlines():
        if ln.startswith('== '):
            cur = ln[3:].strip()
            out[cur] = {}
            continue
        if cur is None or ln.strip() == 'absent':
            continue
        for k, v in re.findall(r'([A-Za-z][\w.-]*)[=:]\s*(-?\d+)\b', ln):
            out[cur].setdefault(k, int(v))
    return out


def counter_delta(c0, c1):
    d = {}
    for name, kv in c1.items():
        for k, v in kv.items():
            b = c0.get(name, {}).get(k)
            if b is not None and v != b:
                d[f'{name.replace("machdep.piano_gpu_", "")}.{k}'] = v - b
    return d


def gpu_events(delta):
    return {k: v for k, v in delta.items() if GPU_EVENT_KEY.search(k.split('.', 1)[1]) and v > 0}


def parse_gui(text):
    return dict(re.findall(r'(\w+)=(\d*)', text))


def gui_down(g0, g1):
    why = []
    for k in ('ws', 'dock', 'finder'):
        if g0.get(k) and g0.get(k) != g1.get(k):
            why.append(f'{k} {g0.get(k)}->{g1.get(k) or "none"}')
    if int(g1.get('ws_ips') or 0) > int(g0.get('ws_ips') or 0):
        why.append('new WindowServer crash report')
    return why


class RunState:
    def __init__(self, run_dir):
        self.dir = Path(run_dir)
        self.dir.mkdir(parents=True, exist_ok=True)
        (self.dir / 'shards').mkdir(exist_ok=True)
        self.results_path = self.dir / 'results.jsonl'
        self.done = {}
        if self.results_path.exists():
            for ln in self.results_path.read_text().splitlines():
                if ln.strip():
                    r = json.loads(ln)
                    self.done[r['actual']] = r
        self.meta_path = self.dir / 'run.json'
        self.meta = json.loads(self.meta_path.read_text()) if self.meta_path.exists() else {}
        self.next_shard = 1 + max([int(p.name[1:]) for p in (self.dir / 'shards').glob('s[0-9]*') if p.name[1:].isdigit()] or [0])
        self.lock = threading.Lock()

    def shard_id(self):
        with self.lock:
            sid = f's{self.next_shard:05d}'
            self.next_shard += 1
            return sid

    def record(self, recs):
        with self.lock:
            with open(self.results_path, 'a') as f:
                for r in recs:
                    f.write(json.dumps(r, sort_keys=True) + '\n')
                    self.done[r['actual']] = r

    def save_meta(self):
        self.meta_path.write_text(json.dumps(self.meta, indent=1, sort_keys=True))


# ----------------------------------------------------------------------------------------------------------------------------
# One shard


def run_shard(target, suite, bin_root, state, run_id, sid, cases, env, log_pred=None, log_sudo=None, percase_map=None):
    """Runs CASES (actual names) as one shard; returns (records, culprit, meta)."""
    mode = suite.mode()
    if mode == 'percase':
        lines = [percase_map[c] for c in cases]
    else:
        lines = cases
    gui = bool(target.gui_secret)
    args = ['shard', target.root, run_id, sid, mode + ('+put' if gui else ''), str(suite.case_timeout), str(suite.shard_timeout),
            target.bindir(suite, bin_root)] + [f'{k}={v}' for k, v in sorted(env.items())] + ['--', suite.program] + suite.run_args
    limit = (suite.shard_timeout or (suite.case_timeout * max(1, len(cases)) + 60)) + 300
    t0 = time.time()
    payload = ('\n'.join(lines) + '\n').encode()
    put_error = None
    try:
        if gui:  # the case file goes first through a plain call; the GUI-session call's stdin carries only the secret
            prc, pout, perr = target.padside(['put', target.root, run_id, sid], stdin=payload, timeout=300)
            if prc != 0 or f'PUT-END {len(lines)}'.encode() not in pout:
                put_error = f'case file put failed (rc={prc}): {(pout + perr).decode(errors="replace")[-200:]}'
        if put_error:
            rc, out, err = 64, b'', b''
        else:
            rc, out, err = target.padside(args, stdin=None if gui else payload, timeout=limit, gui=gui)
    except subprocess.TimeoutExpired:
        rc, out, err = 124, b'', b'host-side timeout of the shard call'
    sdir = state.dir / 'shards' / sid
    sdir.mkdir(parents=True, exist_ok=True)
    (sdir / 'padside.txt').write_bytes(out[-20000:] + b'\n--stderr--\n' + err[-20000:])
    frc, tar, ferr = target.padside(['fetch', target.root, run_id, sid], timeout=600)
    files = {}
    if frc == 0 and tar:
        with tarfile.open(fileobj=io.BytesIO(tar)) as tf:
            for m in tf.getmembers():
                if not (m.isfile() or m.isdir()) or m.name.startswith('/') or '..' in m.name.split('/'):
                    continue
                tf.extract(m, sdir, filter='data')
        for f in sdir.iterdir():
            if f.is_file() and f.name.startswith(sid + '.'):
                files[f.name[len(sid) + 1:]] = f.read_bytes()
        qpa = sdir / f'{sid}.d' / 'test.qpa'
        if qpa.exists():
            files['qpa'] = qpa.read_bytes()
    if log_pred and target.remote:
        cmd = ['logwin', target.root, run_id, sid, log_pred]
        if log_sudo:
            lrc, lout, lerr = target.ssh("sudo -S -p '' /bin/bash " + shlex.quote(f'{target.root}/padside.sh') + ' ' + shlex.join(cmd),
                                         stdin=Path(log_sudo).read_bytes(), timeout=600)
        else:
            lrc, lout, lerr = target.padside(cmd, timeout=600)
        (sdir / f'{sid}.log').write_bytes(lout)
        files['log'] = lout
    end = dict(re.findall(r'(\w+)=(\S+)', files.get('end', b'').decode()))
    meta = {'shard': sid, 'cases': len(cases), 'rc': int(end.get('rc', rc if rc else -1)), 'wd': end.get('wd', 'none'),
            'elapsed': int(end.get('elapsed', int(time.time() - t0))), 'padside_rc': rc,
            'padside_out': out.decode(errors='replace')[-300:]}
    if b'PADSIDE-ERROR' in out:
        meta['error'] = out.decode(errors='replace').strip()[-300:]
    elif put_error:
        meta['error'] = put_error
    elif gui and b'SHARD-END' not in out and 'end' not in files:  # sudo / launchctl refused: nothing ran
        tail = [ln for ln in (out + err).decode(errors='replace').splitlines()
                if ln.strip() and not re.search(r'KEY|TOKEN|SECRET|PASSWORD', ln)][-3:]
        meta['error'] = f'GUI-session launch failed (rc={rc}): ' + ' | '.join(tail)
    c0 = parse_counters(files.get('ctr0', b'').decode(errors='replace'))
    c1 = parse_counters(files.get('ctr1', b'').decode(errors='replace'))
    meta['counter_delta'] = counter_delta(c0, c1)
    meta['gpu_events'] = gpu_events(meta['counter_delta'])
    g0 = parse_gui(files.get('gui0', b'').decode())
    g1 = parse_gui(files.get('gui1', b'').decode())
    meta['gui'] = {'before': g0, 'after': g1, 'down': gui_down(g0, g1) if g0 else []}
    meta['driver_lines'] = first_driver_lines(files.get('log', b'').decode(errors='replace'))
    meta['ips'] = ips_summary(files.get('ips', b'').decode(errors='replace'))
    meta['stderr_head'] = [ln for ln in files.get('err', b'').decode(errors='replace').splitlines()
                           if ln.strip() and not re.search(r'KEY|TOKEN|SECRET|PASSWORD', ln)][:8]
    res, culprit, culprit_detail = suite.parse_run(files, cases, meta)
    recs = []
    for actual in cases:
        if actual in res:
            r = dict(res[actual])
        elif actual == culprit:
            st = 'timeout' if meta['wd'] != 'none' else 'crash'
            r = {'status': st, 'ms': 0, 'detail': '\n'.join((culprit_detail or [])[-8:])}
            r['signal'] = meta['rc'] - 128 if meta['rc'] >= 128 else 0
        else:
            continue
        r.update({'actual': actual, 'case': suite.norm(actual), 'shard': sid})
        recs.append(r)
    meta['culprit'] = culprit
    meta['recorded'] = len(recs)
    (sdir / 'meta.json').write_text(json.dumps(meta, indent=1, sort_keys=True))
    return recs, culprit, meta


STATS_RX = re.compile(r'PianoA830: gpu (clients|pt:) ')   # the kext's periodic statistics ("refused ... 0") are no event


def driver_key(ln):
    """A driver line without its process[pid:tid] prefix and with numbers replaced: lines of one defect compare equal."""
    return re.sub(r'\d+', 'N', re.sub(r'^\S+\[\d+:\w+\] ', '', ln))[:200]


def first_driver_lines(text, n=6):
    """The driver lines that matter for triage: failure / missing / refusal categories and kernel fault lines first."""
    keep = []
    for ln in text.splitlines():
        if STATS_RX.search(ln):
            continue
        if re.search(r'(:failure\]|:missing\]|direct-failure|refus|unsupported|fault|recovery|lost)', ln, re.I):
            keep.append(re.sub(r'^\S+ \S+ +\w+ +', '', ln)[:300])
        if len(keep) >= n:
            break
    return keep


def ips_summary(text):
    if not text:
        return {}
    out = {}
    m = re.search(r'"exception"\s*:\s*\{[^}]*"type"\s*:\s*"(\w+)"[^}]*"signal"\s*:\s*"(\w+)"', text)
    if m:
        out['exception'] = f'{m.group(1)}/{m.group(2)}'
    frames = re.findall(r'"imageIndex"\s*:\s*(\d+)[^}]*?"symbol"\s*:\s*"([^"]+)"', text)
    images = re.findall(r'"name"\s*:\s*"([^"]+)"', text[text.find('"usedImages"'):] if '"usedImages"' in text else '')
    top = []
    for idx, sym in frames[:12]:
        img = images[int(idx)] if int(idx) < len(images) else '?'
        top.append(f'{img}:{sym}'[:160])
    if top:
        out['top'] = top[:6]
    return out


# ----------------------------------------------------------------------------------------------------------------------------
# run


def list_on_target(target, suite, bin_root, state, run_id, env, percase_map):
    if suite.kind == 'percase':
        return list(percase_map)
    if suite.kind == 'deqp' and suite.list_file:
        # a dEQP case tree does not depend on the device: a list made on the host (e.g. from mustpass groups) is used as is
        path = Path(bin_root) / suite.bundle / suite.list_file
        return [ln.strip() for ln in path.read_text().splitlines() if ln.strip() and not ln.startswith('#')]
    args = ['shard', target.root, run_id, 'list', 'list', '120', '600', target.bindir(suite, bin_root)] + \
           [f'{k}={v}' for k, v in sorted(env.items())] + ['--', suite.program] + suite.list_args
    rc, out, err = target.padside(args, stdin=b'', timeout=900, gui=True)
    frc, tar, ferr = target.padside(['fetch', target.root, run_id, 'list'], timeout=600)
    sdir = state.dir / 'list'
    sdir.mkdir(exist_ok=True)
    text = ''
    if frc == 0 and tar:
        with tarfile.open(fileobj=io.BytesIO(tar)) as tf:
            tf.extractall(sdir, filter='data')
        text = (sdir / 'list.out').read_text(errors='replace') if (sdir / 'list.out').exists() else ''
    cases = suite.parse_list(text)
    if not cases:
        raise SystemExit(f'listing on {target.name} gave no cases (rc={rc}): {out.decode()[-300:]} {err.decode()[-300:]}')
    return cases


def select_cases(cases, suite, args):
    sel = cases
    if args.cases:
        want = [ln.strip() for ln in Path(args.cases).read_text().splitlines() if ln.strip() and not ln.startswith('#')]
        pats = [w for w in want if any(ch in w for ch in '*?[')]
        exact = set(w for w in want if w not in pats)
        sel = [c for c in sel if suite.norm(c) in exact or c in exact or any(fnmatch.fnmatchcase(suite.norm(c), p) for p in pats)]
    if args.oracle_select:
        # only the cases whose oracle result has one of these statuses (e.g. DIR:pass,fail leaves out what the Mac
        # does not support; that drops the overclaim class for those cases, so use it for regression runs)
        odir, _, sts = args.oracle_select.rpartition(':')
        want_st = set(sts.split(','))
        ost = {k: r['status'] for k, r in load_results(odir, side_suite(suite.spec, odir))[0].items()}
        sel = [c for c in sel if ost.get(suite.norm(c)) in want_st]
    for pat in args.filter or []:
        neg = pat.startswith('-')
        p = pat[1:] if neg else pat
        sel = [c for c in sel if fnmatch.fnmatchcase(suite.norm(c), p) != neg]
    if args.limit:
        sel = sel[: args.limit]
    return sel


def cmd_run(args):
    suite = Suite.load(args.suite)
    if args.shard_size:
        suite.shard_size = args.shard_size
    if args.case_timeout:
        suite.case_timeout = args.case_timeout
    state = RunState(args.run_dir)
    run_id = re.sub(r'[^A-Za-z0-9._-]', '-', args.run_id or state.meta.get('run_id') or
                    f'{suite.name}-{args.target}-{dt.datetime.now():%m%d-%H%M%S}')
    local_root = args.local_root or str(state.dir / 'target-root')
    target = make_target(args.target, args.pad_root, local_root, args.gui_session)
    env = dict(suite.env)
    for kv in args.env or []:
        k, _, v = kv.partition('=')
        env[k] = v
    extra = []
    if args.candidate:
        cand = Path(args.candidate).resolve()
        redirect = Path(args.redirect_dylib).resolve()
        if not (cand / 'Contents/MacOS/NativeAdrenoMetal').is_file() or not redirect.is_file():
            raise SystemExit('--candidate needs a NativeAdrenoMetal*.bundle and --redirect-dylib')
        if target.remote:
            extra = [(cand, f'_cand/{cand.name}'), (redirect, '_redirect')]
            base = f'{target.root}/bin'
            env['DYLD_INSERT_LIBRARIES'] = f'{base}/_redirect/{redirect.name}'
            env['PIANO_ALT_NAM_EXEC'] = f'{base}/_cand/{cand.name}/Contents/MacOS/NativeAdrenoMetal'
        else:
            env['DYLD_INSERT_LIBRARIES'] = str(redirect)
            env['PIANO_ALT_NAM_EXEC'] = str(cand / 'Contents/MacOS/NativeAdrenoMetal')
    pred = args.log_predicate or (f'(subsystem == "com.unixnu.piano.direct" AND process == "{suite.log_process}") OR '
                                  f'(sender == "PianoA830") OR (process == "{suite.log_process}" AND messageType >= 16)')
    prog = Path(args.bin_root, suite.bundle, suite.program)
    digest = sha256_file(prog) if prog.exists() else None
    if suite.direct:
        suite.shard_size = 1
        suite.direct.bind_run(state, args.bin_root, args.target, digest)
    state.meta.update({'run_id': run_id, 'suite': suite.name, 'suite_spec': suite.spec, 'target': args.target,
                       'pad_root': target.root, 'env': env, 'bin_root': str(Path(args.bin_root).resolve()),
                       'gui_session': bool(target.gui_secret)})
    state.meta.setdefault('started', now_iso())
    if digest:
        state.meta['program_sha256'] = digest
    state.save_meta()
    lock = None
    if target.remote:
        lock = PadLock(args.target, f'conformance {suite.name} run {run_id} (read-only suite processes)',
                       max_hold_s=int(args.max_hold_min * 60), hold_gap_s=args.hold_gap_s, max_wait_s=int(args.max_wait_min * 60),
                       busy_check=not args.no_busy_check)

    stop_reason = None
    stop = threading.Event()
    started = [False]

    def cleanup(signum, _frame):
        """First signal: no new shard; the running shards finish and are recorded, the lock is released at the end (a tablet
        shard keeps running on the pad anyway, so the lock stays ours until it ends). Before the shards start, or on a second
        signal: release the lock and exit at once."""
        nonlocal stop_reason
        if started[0] and not stop.is_set():
            stop_reason = f'SIGNAL {signum}: stopped after the running shard(s) (resumable: rerun the same command)'
            log(stop_reason)
            stop.set()
            return
        if lock:
            lock.release()
        os._exit(130)

    for sg in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        signal.signal(sg, cleanup)
    try:
        if lock:
            lock.acquire()
        target.prepare(suite, args.bin_root, extra)
        rc, out, err = target.padside(['probe', target.root], timeout=120)
        (state.dir / 'probe.txt').write_bytes(out + err)
        percase_map = suite.percase_lines(args.bin_root) if suite.kind == 'percase' else None
        lp = state.dir / 'list-actual.txt'
        if lp.exists():
            cases = lp.read_text().split('\n')
            cases = [c for c in cases if c]
        else:
            cases = list_on_target(target, suite, args.bin_root, state, run_id, env, percase_map)
            lp.write_text('\n'.join(cases) + '\n')
        lo = state.dir / 'list' / 'list.out'
        if lo.exists():
            state.meta['adapters'] = suite.learn_adapters(lo.read_text(errors='replace'))
        suite.learn_order(cases)
        log(f'{len(cases)} cases on {args.target}' + (f'; adapters {state.meta.get("adapters")}' if suite.adapter_rx else ''))
        sel = select_cases(cases, suite, args)
        if suite.direct:
            suite.direct.select(state, cases, sel)
        pending = collections.deque(c for c in sel if c not in state.done or
                                    (args.retry_deferred and state.done[c].get('status') == 'deferred'))
        log(f'{len(sel)} selected, {len(pending)} still to run, shard size {suite.shard_size}, case timeout {suite.case_timeout} s')
        state.meta['selected'] = len(sel)
        state.save_meta()
        qlock = threading.Lock()
        shards_run = [0]
        setup_failures = [0]
        storms = collections.Counter()   # crashing / hanging shards per group

        def worker():
            nonlocal stop_reason
            try:
                work()
            except Exception as e:  # a runner bug must stop the run visibly, never read as "complete"
                import traceback
                traceback.print_exc()
                stop_reason = stop_reason or f'RUNNER-ERROR: {type(e).__name__}: {e}'
                stop.set()

        def work():
            nonlocal stop_reason
            while not stop.is_set():
                with qlock:
                    if not pending:
                        return
                    if args.max_shards and shards_run[0] >= args.max_shards:
                        stop_reason = stop_reason or f'max shards {args.max_shards}'
                        stop.set()
                        return
                    shard = [pending.popleft() for _ in range(min(suite.shard_size, len(pending)))]
                    shards_run[0] += 1
                if lock:
                    lock.maybe_cycle()
                sid = state.shard_id()
                recs, culprit, meta = run_shard(target, suite, args.bin_root, state, run_id, sid, shard, env,
                                                pred if not args.no_log else None, args.log_sudo, percase_map)
                if meta.get('error'):
                    stop_reason = 'padside error: ' + meta['error']
                    stop.set()
                    with qlock:
                        pending.extendleft(reversed(shard))
                    return
                got = {r['actual'] for r in recs}
                rest = [c for c in shard if c not in got]
                if not recs and rest:
                    if meta['rc'] == 0 and meta['wd'] == 'none':
                        # the process ended normally and reported none of them: names the program does not know
                        recs = [{'actual': c, 'case': suite.norm(c), 'shard': sid, 'status': 'missing', 'ms': 0, 'detail': ''}
                                for c in shard]
                    else:
                        # zero progress: the first case takes the blame so the run always advances
                        first = rest[0]
                        recs = [{'actual': first, 'case': suite.norm(first), 'shard': sid,
                                 'status': 'timeout' if meta['wd'] != 'none' else 'crash', 'ms': 0, 'setup': True,
                                 'signal': meta['rc'] - 128 if meta['rc'] >= 128 else 0,
                                 'detail': 'no case output (setup failure?) ' + ' | '.join(meta['stderr_head'][:3])}]
                        culprit = first
                        with qlock:
                            setup_failures[0] += 1
                            if setup_failures[0] >= args.max_setup_failures:
                                stop_reason = (f'SETUP-FAILURE: {setup_failures[0]} shards in a row ended before any case '
                                               f'(rc={meta["rc"]} wd={meta["wd"]}): ' + ' | '.join(meta['stderr_head'][:3]))
                                stop.set()
                else:
                    with qlock:
                        setup_failures[0] = 0
                if meta['rc'] == 0 and meta['wd'] == 'none' and suite.kind not in ('percase', 'deqp'):
                    # (a dEQP run that stops early, e.g. "Test run was ABORTED!" after a device loss, reported what it
                    # ran: its other cases go back to the queue below)
                    have = {r['actual'] for r in recs}
                    for c in shard:  # the process ended normally without these: the filter did not match them
                        if c not in have:
                            recs.append({'actual': c, 'case': suite.norm(c), 'shard': sid, 'status': 'missing', 'ms': 0,
                                         'detail': ''})
                for r in recs:
                    r['gpu_events'] = meta['gpu_events']
                    if r['status'] in ('crash', 'timeout') and r['actual'] == culprit:
                        r['driver_lines'] = meta['driver_lines']
                        r['ips'] = meta['ips']
                state.record(recs)
                done_now = {r['actual'] for r in recs}
                rest = [c for c in shard if c not in done_now]
                deferred, grp = [], suite.group(suite.norm(culprit)) if culprit else None
                with qlock:
                    pending.extendleft(reversed(rest))
                    if grp and args.storm and len(recs) <= 3:
                        # a crash storm (one defect hit case after case, e.g. a device loss that aborts the process) costs a
                        # process start per case: after --storm crashing shards that recorded at most 3 cases, the group's
                        # pending cases wait (deferred); crashes far apart in a big group are no storm
                        storms[grp] += 1
                        if storms[grp] >= args.storm:
                            deferred = [c for c in pending if suite.group(suite.norm(c)) == grp]
                            if deferred:
                                keep = [c for c in pending if suite.group(suite.norm(c)) != grp]
                                pending.clear()
                                pending.extend(keep)
                if deferred:
                    state.record([{'actual': c, 'case': suite.norm(c), 'shard': sid, 'status': 'deferred', 'ms': 0,
                                   'detail': f'crash storm: {storms[grp]} shards of {grp} crashed or hung'} for c in deferred])
                    log(f'STORM {grp}: {storms[grp]} short shards crashed or hung; {len(deferred)} pending cases deferred '
                        f'(run --retry-deferred --storm 0 to run them)')
                counts = collections.Counter(r['status'] for r in recs)
                log(f'{sid}: {len(shard)} cases rc={meta["rc"]} wd={meta["wd"]} {meta["elapsed"]} s '
                    f'{dict(counts)} culprit={culprit or "-"} gpu={meta["gpu_events"] or "-"} left={len(pending)}')
                if meta['gui']['down'] and target.remote:
                    stop_reason = 'GUI-DOWN: ' + '; '.join(meta['gui']['down']) + f' after shard {sid}'
                    (state.dir / 'GUI-DOWN').write_text(stop_reason + '\n' + json.dumps(meta, indent=1) + '\n')
                    stop.set()
                    return

                if suite.direct and (reason := suite.direct.stop_reason(recs[0])):
                    stop_reason = f'{shard[0]} ({recs[0]["owner"]}): {reason}'
                    stop.set()
                    return

        jobs = 1 if target.remote or suite.direct else max(1, args.jobs)
        threads = [threading.Thread(target=worker, daemon=True) for _ in range(jobs)]
        started[0] = True
        for t in threads:
            t.start()
        for t in threads:
            while t.is_alive():   # a timed join keeps the main thread responsive to signals
                t.join(0.5)
    except WaitTimeout as e:
        stop_reason = f'WAIT-LIMIT: {e} (resumable: rerun the same command)'
    finally:
        if lock:
            lock.release()
            state.meta.setdefault('lock_holds', []).extend([[dt.datetime.fromtimestamp(a).strftime('%H:%M:%S'),
                                                              dt.datetime.fromtimestamp(b).strftime('%H:%M:%S')]
                                                             for a, b in lock.holds])
    state.meta['finished'] = now_iso()
    state.meta['stop_reason'] = stop_reason
    counts = collections.Counter(r['status'] for r in state.done.values())
    state.meta['counts'] = dict(counts)
    state.save_meta()
    log(f'RUN-END {run_id}: {dict(counts)} stop={stop_reason or "complete"}')
    incomplete = suite.direct and suite.direct.write(state.dir)
    if stop_reason and stop_reason.startswith('GUI-DOWN'):
        log('GUI-DOWN: the tablet desktop stopped; do not reboot from here, tell the lead')
        return 4
    return 0 if not (stop_reason or incomplete) else 2


# ----------------------------------------------------------------------------------------------------------------------------
# report


def side_suite(spec, run_dir):
    """SPEC with the adapter names and the list order RUN_DIR's own listing saw (each side has its own GPU name)."""
    s = Suite(spec)
    lo = Path(run_dir, 'list', 'list.out')
    if lo.exists():
        s.learn_adapters(lo.read_text(errors='replace'))
    la = Path(run_dir, 'list-actual.txt')
    if la.exists():
        s.learn_order([a for a in la.read_text().split('\n') if a])
    return s


def load_results(run_dir, suite=None):
    """Records by case id: the id stored at run time, or SUITE's normalization of the actual name (a spec whose
    normalization changed after the run, e.g. Dawn's truncated parameter names)."""
    st = RunState(run_dir)
    key = (lambda r: suite.norm(r['actual'])) if suite else (lambda r: r['case'])
    by_case = {}
    for r in st.done.values():
        r['case'] = key(r)
        by_case[r['case']] = r
    tri = Path(run_dir, 'triage.jsonl')
    solo = collections.defaultdict(list)
    if tri.exists():
        for ln in tri.read_text().splitlines():
            if ln.strip():
                r = json.loads(ln)
                r['case'] = key(r)
                solo[r['case']].append(r)
    return by_case, st.meta, solo


BAD = ('fail', 'crash', 'timeout')


def compare_raw(o, d, oracle_dir, run_dir, spec_tol):
    """Pixel comparison of the matrix's readback files with a per-format tolerance: (same?, detail)."""
    po = Path(oracle_dir, 'shards', o['shard'], f'{o["shard"]}.d', o.get('raw', ''))
    pd = Path(run_dir, 'shards', d['shard'], f'{d["shard"]}.d', d.get('raw', ''))
    if not o.get('raw') or not d.get('raw'):
        return o.get('hash') == d.get('hash'), 'hash only'
    if not po.is_file() or not pd.is_file():
        return o.get('hash') == d.get('hash'), 'raw missing; hash compared'
    a, b = po.read_bytes(), pd.read_bytes()
    if a == b:
        return True, 'identical'
    if len(a) != len(b):
        return False, f'size {len(a)} vs {len(b)}'
    tol = o.get('tol') or spec_tol.get('default', 'u8:2:0')
    kind, ch_tol, px_frac = (tol.split(':') + ['0', '0'])[:3]
    ch_tol, px_frac = float(ch_tol), float(px_frac)
    import struct
    if kind == 'f32':
        fa = struct.unpack(f'<{len(a) // 4}f', a)
        fb = struct.unpack(f'<{len(b) // 4}f', b)
        bad = [i for i, (x, y) in enumerate(zip(fa, fb)) if not (abs(x - y) <= ch_tol * max(1.0, abs(x)) or (x != x and y != y))]
        nch = len(fa)
    elif kind == 'f16':
        fa = struct.unpack(f'<{len(a) // 2}e', a)
        fb = struct.unpack(f'<{len(b) // 2}e', b)
        bad = [i for i, (x, y) in enumerate(zip(fa, fb)) if not (abs(x - y) <= ch_tol * max(1.0, abs(x)) or (x != x and y != y))]
        nch = len(fa)
    elif kind == 'u16':
        fa = struct.unpack(f'<{len(a) // 2}H', a)
        fb = struct.unpack(f'<{len(b) // 2}H', b)
        bad = [i for i, (x, y) in enumerate(zip(fa, fb)) if abs(x - y) > ch_tol]
        nch = len(fa)
    elif kind == 'u32':
        fa = struct.unpack(f'<{len(a) // 4}I', a)
        fb = struct.unpack(f'<{len(b) // 4}I', b)
        bad = [i for i, (x, y) in enumerate(zip(fa, fb)) if abs(x - y) > ch_tol]
        nch = len(fa)
    else:
        bad = [i for i, (x, y) in enumerate(zip(a, b)) if abs(x - y) > ch_tol]
        nch = len(a)
    w, h = o.get('w') or 1, o.get('h') or 1
    per_px = max(1, nch // max(1, w * h))
    bad_px = len({i // per_px for i in bad})
    frac = bad_px / max(1, w * h)
    same = frac <= px_frac
    first = bad[0] // per_px if bad else 0
    return same, f'{bad_px}/{w * h} px differ (tol {tol}); first at ({first % w},{first // w})'


def shape(text):
    """A failure message reduced to its shape: numbers, hex and long tokens replaced, so equal defects group together."""
    t = (text or '').strip().splitlines()
    t = [ln for ln in t if ln.strip() and not ln.startswith('Stack trace') and not re.match(r'^\S*:\d+: Failure$', ln.strip())][:2]
    s = ' / '.join(t)
    s = re.sub(r'/[^\s:]+/', '', s)
    s = re.sub(r'0x[0-9a-fA-F]+', 'H', s)
    s = re.sub(r'\d+(\.\d+)?', 'N', s)
    s = re.sub(r'\s+', ' ', s)
    return s[:160]


def classify(o, d):
    if o is None:
        return 'absent-oracle'
    if d is None:
        return 'absent-device'
    os_, ds = o['status'], d['status']
    if ds in ('missing', 'deferred'):
        return 'not-run'
    if os_ == ds:
        return 'same'
    if ds == 'crash':
        return 'crash'
    if ds == 'timeout':
        return 'timeout' if os_ != 'timeout' else 'same'
    if os_ == 'pass' and ds == 'fail':
        return 'regress'
    if os_ == 'pass' and ds == 'skip':
        return 'capability'
    if os_ == 'skip' and ds == 'fail':
        return 'overclaim'
    if ds == 'pass':
        return 'device-better'
    return 'oracle-bad'


class Expectations:
    """Known tablet defects: PATTERN<TAB>CLASSES<TAB>ID<TAB>NOTE (CLASSES: comma list or *; PATTERN: fnmatch on the case id)."""

    def __init__(self, path=None):
        self.rows = []
        if path and Path(path).exists():
            for n, ln in enumerate(Path(path).read_text().splitlines(), 1):
                if not ln.strip() or ln.lstrip().startswith('#'):
                    continue
                parts = ln.split('\t')
                if len(parts) < 3:
                    raise SystemExit(f'{path}:{n}: need PATTERN<TAB>CLASSES<TAB>ID[<TAB>NOTE]')
                self.rows.append({'pattern': parts[0].strip(), 'classes': [c.strip() for c in parts[1].split(',')],
                                  'id': parts[2].strip(), 'note': parts[3].strip() if len(parts) > 3 else '', 'line': n,
                                  'hits': 0, 'fixed': 0})

    def match(self, case, cls=None):
        for r in self.rows:
            if fnmatch.fnmatchcase(case, r['pattern']) and (cls is None or '*' in r['classes'] or cls in r['classes']):
                return r
        return None


def cmd_report(args):
    # case ids are re-made on both sides from the actual names with one spec (--suite, else the run's own), each side
    # with the adapter names and the list order of its own listing
    if args.suite:
        spec = json.loads(Path(args.suite).read_text())
    else:
        metas = [json.loads(m.read_text()) for m in (Path(args.run, 'run.json'), Path(args.oracle, 'run.json')) if m.exists()]
        spec = next((m['suite_spec'] for m in metas if m.get('suite_spec')), {})
    oracle, ometa, _ = load_results(args.oracle, side_suite(spec, args.oracle) if spec else None)
    dev, dmeta, solo = load_results(args.run, side_suite(spec, args.run) if spec else None)
    suite = side_suite(spec, args.run) if spec else None
    exp = Expectations(args.expectations)
    # a case the device listed but did not run (--limit, --oracle-select, a stopped run) is not-run, not absent-device
    listed = set()
    lp = Path(args.run, 'list-actual.txt')
    if suite and lp.exists():
        listed = {suite.norm(a) for a in lp.read_text().split('\n') if a}
    rows = []
    for case in sorted(set(oracle) | set(dev)):
        o, d = oracle.get(case), dev.get(case)
        cls = classify(o, d)
        if cls == 'absent-device' and case in listed:
            cls = 'not-run'
        pix = ''
        if cls == 'same' and o['status'] == 'pass' and suite and suite.kind == 'matrix':
            same, pix = compare_raw(o, d, args.oracle, args.run, suite.tolerance)
            if not same:
                cls = 'pixel'
        rows.append({'case': case, 'cls': cls, 'oracle': o['status'] if o else None, 'device': d['status'] if d else None,
                     'detail': (d or {}).get('detail', ''), 'pix': pix, 'rec': d or {}})
    counts = collections.Counter(r['cls'] for r in rows)
    groups = collections.OrderedDict()
    new_rows, known_rows, fixed_rows = [], [], []
    for r in rows:
        if r['cls'] in DEFECT_CLASSES:
            e = exp.match(r['case'], r['cls'])
            if e:
                e['hits'] += 1
                r['known'] = e['id']
                known_rows.append(r)
            else:
                new_rows.append(r)
        elif r['cls'] == 'same':
            e = exp.match(r['case'])
            if e:
                e['fixed'] += 1
                fixed_rows.append({'case': r['case'], 'id': e['id']})
    for r in rows:
        if r['cls'] not in DEFECT_CLASSES:
            continue
        rec = r['rec']
        grp = suite.group(r['case']) if suite else r['case'].split('.')[0]
        if r['cls'] in ('crash', 'timeout'):
            lines = [ln for ln in rec.get('driver_lines', []) if not STATS_RX.search(ln)]
            msg = driver_key(lines[0]) if lines else 'signal %s' % rec.get('signal', '?')
            top = (rec.get('ips') or {}).get('top', [])
            if top:
                msg += ' @ ' + top[0]
        elif r['cls'] == 'pixel':
            msg = 'readback differs'
        else:
            msg = shape(r['detail'])
        key = (grp, r['cls'], msg, 'known' if r.get('known') else 'new')
        g = groups.setdefault(key, {'group': grp, 'cls': r['cls'], 'signature': msg, 'known': r.get('known'), 'cases': [],
                                    'gpu_events': collections.Counter(), 'driver_lines': collections.Counter(), 'solo': []})
        g['cases'].append(r['case'])
        for k, v in (rec.get('gpu_events') or {}).items():
            g['gpu_events'][k] += v
        for ln in rec.get('driver_lines', [])[:2]:
            if not STATS_RX.search(ln):
                g['driver_lines'][driver_key(ln)] += 1
        for s in solo.get(r['case'], []):
            cap = r['cls'] == 'capability' and s['status'] == 'skip'   # the device declines it again: reproduced
            g['solo'].append({'case': r['case'], 'status': s['status'], 'driver_lines': s.get('driver_lines', [])[:2],
                              'repro': s.get('repro', s['status'] in BAD) or cap, 'repro_list': s.get('repro_list') or
                              ([r['case']] if s['status'] in BAD or cap else []), 'mode': 'solo' if cap else s.get('mode', 'solo')})
    out = Path(args.out or Path(args.run) / 'report')
    out.mkdir(parents=True, exist_ok=True)
    gl = []
    for i, ((grp, cls, msg, kn), g) in enumerate(sorted(groups.items(), key=lambda kv: (kv[0][3] != 'new', -len(kv[1]['cases']))), 1):
        gid = f'G{i:03d}'
        (out / f'{gid}.cases').write_text('\n'.join(g['cases']) + '\n')
        repro = sorted((s for s in g['solo'] if s['repro']), key=lambda s: len(s['repro_list']))
        if not g['driver_lines']:  # a failing (not crashing) case's lines come from its solo rerun, where they are its own
            for s in g['solo']:
                for ln in s['driver_lines']:
                    if not STATS_RX.search(ln):
                        g['driver_lines'][driver_key(ln)] += 1
        if repro:
            (out / f'{gid}.repro').write_text('\n'.join(repro[0]['repro_list']) + '\n')
        gl.append({'id': gid, 'group': grp, 'cls': cls, 'signature': msg, 'known': g['known'], 'n': len(g['cases']),
                   'first': g['cases'][0], 'gpu_events': dict(g['gpu_events']), 'driver_lines': [k for k, _ in g['driver_lines'].most_common(2)],
                   'solo_tried': len(g['solo']), 'solo_repro': sum(1 for s in g['solo'] if s['repro'] and s['mode'] == 'solo'),
                   'repro_mode': repro[0]['mode'] if repro else ('not-reproduced' if g['solo'] else 'untried'),
                   'repro_list': repro[0]['repro_list'] if repro else [],
                   'repro': repro[0]['case'] if repro else (g['cases'][0] if not g['solo'] else None)})
    stale = [e for e in exp.rows if not e['hits'] and not e['fixed']]
    rep = {'oracle': str(args.oracle), 'run': str(args.run), 'suite': spec.get('name'), 'counts': dict(counts),
           'new': len(new_rows), 'known': len(known_rows), 'fixed': fixed_rows, 'stale_expectations': [e['pattern'] for e in stale],
           'groups': gl, 'oracle_meta': {k: ometa.get(k) for k in ('target', 'started', 'finished', 'program_sha256', 'counts')},
           'device_meta': {k: dmeta.get(k) for k in ('target', 'started', 'finished', 'program_sha256', 'counts', 'stop_reason')}}
    storm = collections.Counter(suite.group(c) if suite else c.split('.')[0] for c, d in dev.items()
                                if d.get('status') == 'deferred')
    rep['deferred'] = dict(storm)
    (out / 'report.json').write_text(json.dumps(rep, indent=1, sort_keys=True))
    md = [f'# Conformance diff: {spec.get("name")}', '',
          f'Oracle `{args.oracle}` ({ometa.get("target")}, {ometa.get("finished")}), device `{args.run}` ({dmeta.get("target")}, '
          f'{dmeta.get("finished")}, stop: {dmeta.get("stop_reason") or "complete"}).', '',
          'Class counts: ' + ', '.join(f'{k} {v}' for k, v in sorted(counts.items())), '',
          *([('Deferred after a crash storm (not run; `run --retry-deferred --storm 0` runs them): ' +
              ', '.join(f'{k} {v}' for k, v in storm.most_common())), ''] if storm else []),
          f'**NEW differences: {len(new_rows)}** in {sum(1 for g in gl if not g["known"])} groups; known: {len(known_rows)}; '
          f'fixed (expected defect now equal to the oracle): {len(fixed_rows)}; stale expectation rows: {len(stale)}.', '',
          '| id | class | group | cases | signature | GPU events | driver line | solo repro | smallest repro list |',
          '|---|---|---|---|---|---|---|---|---|']
    for g in gl:
        md.append(f'| {g["id"]}{" (known " + g["known"] + ")" if g["known"] else ""} | {g["cls"]} | {g["group"]} | {g["n"]} | '
                  f'{g["signature"].replace("|", "/")[:120]} | {", ".join(f"{k}+{v}" for k, v in g["gpu_events"].items()) or "-"} | '
                  f'{(g["driver_lines"][0] if g["driver_lines"] else "-").replace("|", "/")[:100]} | '
                  f'{g["solo_repro"]}/{g["solo_tried"]} | ' +
                  (f'{len(g["repro_list"])} case(s), {g["repro_mode"]}: `{g["repro_list"][-1]}` ({g["id"]}.repro)'
                   if g['repro_list'] else f'{g["repro_mode"]}: `{g["repro"] or "-"}`') + ' |')
    if fixed_rows:
        md += ['', '## Fixed (expected defects that now match the oracle)', ''] + [f'- `{f["case"]}` ({f["id"]})' for f in fixed_rows[:200]]
    if stale:
        md += ['', '## Stale expectation rows (match no case)', ''] + [f'- `{e["pattern"]}` ({e["id"]})' for e in stale]
    (out / 'report.md').write_text('\n'.join(md) + '\n')
    print('\n'.join(md[:12 + min(len(gl), 40)]))
    return 3 if new_rows else 0


# ----------------------------------------------------------------------------------------------------------------------------
# triage: solo reruns of each NEW group's first cases on the device (each case alone in its own process)


def cmd_triage(args):
    suite = Suite.load(args.suite)
    rep = json.loads(Path(args.report or Path(args.run_dir) / 'report' / 'report.json').read_text())
    state = RunState(args.run_dir)
    run_id = state.meta['run_id']
    target = make_target(args.target, args.pad_root, args.local_root or str(state.dir / 'target-root'), args.gui_session)
    env = dict(state.meta.get('env') or suite.env)
    suite = side_suite(suite.spec, state.dir)
    actual_of = {suite.norm(r['actual']): r['actual'] for r in state.done.values()}   # the report's ids (current spec)
    tp = state.dir / 'triage.jsonl'   # resumable: a case triaged before (a run stopped at the wait limit) is not rerun
    tried = {json.loads(ln)['actual'] for ln in tp.read_text().splitlines() if ln.strip()} if tp.exists() else set()
    todo = []
    for g in rep['groups']:
        if g['known'] and not args.include_known:
            continue
        cases = Path(args.report_dir or Path(args.run_dir) / 'report', f'{g["id"]}.cases').read_text().split()
        todo += [(c, g['cls']) for c in cases[: args.per_group] if c in actual_of and actual_of[c] not in tried]
    log(f'triage: {len(todo)} cases (solo rerun; shard-prefix bisection when the solo rerun does not reproduce)'
        + (f'; {len(tried)} triaged before' if tried else ''))
    lock = PadLock(args.target, f'conformance triage {run_id}', max_hold_s=int(args.max_hold_min * 60), hold_gap_s=args.hold_gap_s,
                   max_wait_s=int(args.max_wait_min * 60), busy_check=not args.no_busy_check) if target.remote else None
    percase_map = suite.percase_lines(state.meta['bin_root']) if suite.kind == 'percase' else None
    pred = (f'(subsystem == "com.unixnu.piano.direct" AND process == "{suite.log_process}") OR (sender == "PianoA830") OR '
            f'(process == "{suite.log_process}" AND messageType >= 16)')

    def shard_order(rec):
        """the cases of the shard that recorded REC, in run order (actual names)"""
        f = state.dir / 'shards' / rec.get('shard', '') / f'{rec.get("shard", "")}.cases'
        if not f.exists():
            return []
        return [ln.split('\t', 1)[0] for ln in f.read_text().splitlines() if ln.strip()]

    def attempt(lst, target_actual, cls, orig):
        """runs LST as one shard; (reproduced?, record of TARGET_ACTUAL, meta)"""
        if lock:
            lock.maybe_cycle()
        sid = 't' + state.shard_id()[1:]
        recs, culprit, meta = run_shard(target, suite, state.meta['bin_root'], state, run_id, sid, lst, env,
                                        pred if target.remote else None, args.log_sudo, percase_map)
        r = next((x for x in recs if x['actual'] == target_actual), None)
        if r is None:
            r = {'case': suite.norm(target_actual), 'actual': target_actual,
                 'status': 'blocked' if culprit and culprit != target_actual else 'missing', 'shard': sid}
        bad = r['status'] in BAD or (cls == 'pixel' and r.get('hash') and r.get('hash') == orig.get('hash')
                                     and r.get('status') == orig.get('status')) or (cls == 'capability' and r['status'] == 'skip')
        if meta['gui']['down'] and target.remote:
            (state.dir / 'GUI-DOWN').write_text('during triage: ' + '; '.join(meta['gui']['down']) + '\n')
            raise GuiDown('; '.join(meta['gui']['down']))
        return bool(bad), r, meta

    try:
        if lock:
            lock.acquire()
        target.prepare(suite, state.meta['bin_root'])
        with open(state.dir / 'triage.jsonl', 'a') as f:
            for c, cls in todo:
                a = actual_of[c]
                orig = state.done[a]
                ok, r, meta = attempt([a], a, cls, orig)
                r.update({'driver_lines': meta['driver_lines'], 'gpu_events': meta['gpu_events'], 'mode': 'solo', 'repro': ok,
                          'repro_list': [c] if ok else [], 'tries': 1})
                if not ok and args.bisect:
                    order = shard_order(orig)
                    prefix = order[: order.index(a)][-args.max_prefix:] if a in order else []
                    if prefix:
                        ok2, r2, _ = attempt(prefix + [a], a, cls, orig)
                        r['tries'] += 1
                        if ok2:
                            steps = 0
                            while len(prefix) > 1 and steps < args.bisect_steps:  # the nearest half first
                                steps += 1
                                half = len(prefix) // 2
                                near, far = prefix[half:], prefix[:half]
                                okn, _, _ = attempt(near + [a], a, cls, orig)
                                r['tries'] += 1
                                if okn:
                                    prefix = near
                                    continue
                                okf, _, _ = attempt(far + [a], a, cls, orig)
                                r['tries'] += 1
                                if okf:
                                    prefix = far
                                    continue
                                break  # needs cases from both halves
                            r.update({'mode': 'prefix', 'repro': True,
                                      'repro_list': [suite.norm(x) for x in prefix] + [c]})
                        else:
                            r['mode'] = 'not-reproduced'
                f.write(json.dumps(r, sort_keys=True) + '\n')
                f.flush()
                log(f'triage {c}: {r["status"]} mode={r["mode"]} repro={r["repro"]} list={len(r["repro_list"])} '
                    f'tries={r["tries"]} {meta["driver_lines"][:1]}')
    except GuiDown as e:
        log(f'GUI-DOWN during triage ({e}): stopping')
        return 4
    except WaitTimeout as e:
        log(f'WAIT-LIMIT {e}')
        return 2
    finally:
        if lock:
            lock.release()
    return 0


class GuiDown(Exception):
    pass


def cmd_status(args):
    st = RunState(args.run_dir)
    counts = collections.Counter(r['status'] for r in st.done.values())
    print(json.dumps({'run_id': st.meta.get('run_id'), 'selected': st.meta.get('selected'), 'recorded': len(st.done),
                      'counts': dict(counts), 'stop_reason': st.meta.get('stop_reason'), 'finished': st.meta.get('finished')}, indent=1))
    return 0


def main(argv=None):
    if sys.version_info < (3, 12):  # tarfile extraction filters
        raise SystemExit(f'conformance.py needs Python 3.12 or later (this is {sys.version.split()[0]}); set CONFORMANCE_PYTHON')
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)

    def lockopts(p):
        p.add_argument('--pad-root', default=DEFAULT_PAD_ROOT)
        p.add_argument('--local-root', help='target root for mac/local (default RUN_DIR/target-root)')
        p.add_argument('--max-hold-min', type=float, default=15, help='daytime hold limit per lock hold (0 = none)')
        p.add_argument('--hold-gap-s', type=int, default=120)
        p.add_argument('--max-wait-min', type=float, default=30, help='stop (resumable) after waiting this long for the pad')
        p.add_argument('--no-busy-check', action='store_true', help='do not wait for pipeline tmux sessions (self-tests only)')
        p.add_argument('--log-sudo', help='secret file for sudo -S when the unified log needs root (passed on stdin only)')
        p.add_argument('--gui-session', metavar='SECRET_FILE',
                       help='tablet: run the suite processes as the console user inside the GUI session (sudo -S, launchctl '
                            'asuser, sudo -u; the secret is passed on stdin only); needed by suites that open windows')

    p = sub.add_parser('run')
    p.add_argument('--suite', required=True)
    p.add_argument('--target', required=True)
    p.add_argument('--run-dir', required=True)
    p.add_argument('--bin-root', required=True)
    p.add_argument('--run-id')
    p.add_argument('--cases', help='file of case ids (normalized; globs allowed) to run')
    p.add_argument('--filter', action='append', help='glob on the case id; --filter=-GLOB excludes; repeatable')
    p.add_argument('--oracle-select', metavar='ORACLE_DIR:STATUS,...',
                   help='run only cases whose oracle status is listed (e.g. DIR:pass,fail)')
    p.add_argument('--limit', type=int)
    p.add_argument('--shard-size', type=int)
    p.add_argument('--case-timeout', type=int)
    p.add_argument('--max-shards', type=int)
    p.add_argument('--storm', type=int, default=8,
                   help='defer the pending cases of a group after this many of its shards crashed or hung with at most 3 '
                        'cases recorded (0 = never)')
    p.add_argument('--retry-deferred', action='store_true', help='run the cases a crash storm deferred (with --storm 0)')
    p.add_argument('--max-setup-failures', type=int, default=3,
                   help='stop when this many shards in a row end before their first case')
    p.add_argument('--jobs', type=int, default=1, help='parallel shards on a local target (a tablet always runs one)')
    p.add_argument('--env', action='append', help='VAR=VALUE for the suite process')
    p.add_argument('--candidate', help='a NativeAdrenoMetal*.bundle loaded into the suite processes only (redirect method)')
    p.add_argument('--redirect-dylib', help='the built redirect_nam.dylib for --candidate')
    p.add_argument('--no-log', action='store_true')
    p.add_argument('--log-predicate')
    lockopts(p)
    p.set_defaults(fn=cmd_run)

    p = sub.add_parser('report')
    p.add_argument('--oracle', required=True)
    p.add_argument('--run', required=True)
    p.add_argument('--suite', help="the suite spec (default: the run's own): case ids are re-made from the actual names")
    p.add_argument('--expectations')
    p.add_argument('--out')
    p.set_defaults(fn=cmd_report)

    p = sub.add_parser('triage')
    p.add_argument('--suite', required=True)
    p.add_argument('--target', required=True)
    p.add_argument('--run-dir', required=True)
    p.add_argument('--report')
    p.add_argument('--report-dir')
    p.add_argument('--per-group', type=int, default=2)
    p.add_argument('--no-bisect', dest='bisect', action='store_false',
                   help='only solo reruns (default: when a solo rerun does not reproduce, rerun behind its shard prefix and bisect)')
    p.add_argument('--max-prefix', type=int, default=64)
    p.add_argument('--bisect-steps', type=int, default=6)
    p.add_argument('--include-known', action='store_true')
    lockopts(p)
    p.set_defaults(fn=cmd_triage)

    p = sub.add_parser('status')
    p.add_argument('--run-dir', required=True)
    p.set_defaults(fn=cmd_status)
    args = ap.parse_args(argv)
    return args.fn(args)


if __name__ == '__main__':
    sys.exit(main())
