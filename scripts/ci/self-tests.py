#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The repository's self-tests: the host tests that need no Apple content, no build output (out/) and no tablet.

    python3 scripts/ci/self-tests.py [--list] [--only SUBSTR ...] [--jobs N] [--junit FILE] [--shard I/N]

What runs:
  - additional native, shell and userspace recipes in scripts/ci/host_inventory.py;
  - Python test scripts (test-*.py, test_*.py, run-*-tests.py, run-*-host.py) under package/, tooling/, firmware/, scripts/, tests/;
  - shell test scripts (test-*.sh, run-tests.sh, run-*-host.sh, tests/run.sh) there;
  - C/C++ host tests (package/**/tests/*.c, *.cpp) whose header carries their build line
    (`c++ -std=c++20 ... NAME.cpp -o /tmp/NAME && /tmp/NAME`): compiled in their own directory, the binary in a temporary
    directory, then run.
Entries in scripts/ci/self-tests.skip are excluded from standalone runs unless a dedicated recipe now
generates the missing panel header.
The reason identifies the enclosing suite or explains why a test is left out. Tests without a standalone recipe are reported
unless they have a skip entry, so a new test cannot fall out of CI unnoticed.

Entries in scripts/ci/self-tests.mac (same form) need macOS or an arm64 Mac: on Linux they are skipped. With PIANO_COMPUTE=build (the job
queues set it) the other tests run on the build machine and these run here; --shard and --junit, CI's options, run everything here.

Each test runs with an empty HOME, a private TMPDIR, and without PIANO_* or GIT_* variables. The runner removes the temporary
directory when the test finishes, including after a timeout. The summary ends with up to ten of the slowest tests.
Exit status 1 when any test fails. A test that exits 75 (host too slow, no verdict) runs again alone at the end.
Known slow suites are queued first. For wrappers that support CI_SUBJOBS, inner jobs use CPU slots left by the outer pool.

--shard I/N runs shard I of a split into N shards, for runners that would not finish the whole list in their time limit.
The tests are taken in falling estimated time (ties by path) and each joins the shard with the least estimated time so far:
the split depends on the paths and the estimates only, so every shard of a run computes the same one, whatever its --only.
"""
import argparse
import concurrent.futures
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from xml.etree import ElementTree

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

ROOT = Path(__file__).resolve().parents[2]
SKIP_FILE = ROOT / 'scripts/ci/self-tests.skip'
# Like the skip file, the Piano inventory belongs to the project. A minimal
# exported runner can still discover scripts in a synthetic repository.
inventory = None
if (ROOT / 'scripts/ci/host_inventory.py').is_file():
    import host_inventory as inventory
MAC_FILE = ROOT / 'scripts/ci/self-tests.mac'
sys.path.insert(0, str(ROOT / 'tooling/pipeline'))
try:
    from compute import elsewhere
except ModuleNotFoundError:
    def elsewhere(*_a, **_k):
        return False
A830_HOST_TESTS = 'package/PianoA830/adreno830/tests/run-host-tests.py'
CHARGE_HOST_TESTS = 'package/PianoPower/tests/run-charge-host.sh'
VIDEO_HOST_TESTS = 'package/PianoVideo/tests/run-bringup-host.sh'
CAMERA_HOST_TESTS = 'package/PianoCamera/tests/run-camera-host.sh'
PARALLEL_SHELL_SUITES = {CHARGE_HOST_TESTS, VIDEO_HOST_TESTS, CAMERA_HOST_TESTS}
# Approximate wall times from macos-26 CI (run 47739358377: four workers, the heaviest suites four at a time). Unmeasured
# suites count as one second and keep discovery order. test_pad_install.py had not finished there after 727 s when the job
# was cancelled (359 s alone on an M5 Pro): its figure is an estimate.
ESTIMATED_SECONDS = {
    # 104 s of processor time on the development Mac on 2026-12-27: an installation cut at each of its changes, resumed and checked.
    'tooling/installer/tests/test_tablet.py': 230,
    'tooling/release/test-pack-maint-release.py': 100,
    'tooling/release/test-host-install-scripts.py': 5,
    'tooling/w49-ultimate-installer/tests/test_pad_install.py': 1200,
    'tooling/persist/test-k273-only.py': 1144,
    CAMERA_HOST_TESTS: 1132,
    'tooling/persist/test-persist.py': 708,
    'tooling/persist/test-full-rollback.py': 600,
    CHARGE_HOST_TESTS: 657,
    A830_HOST_TESTS: 566,
    VIDEO_HOST_TESTS: 476,
    'tooling/userland/test-boot-quiet.py': 326,
    'tooling/userland/test-stage.py': 283,
    'tooling/native/piano-osk/tests/run-osk-host.sh': 272,
    'tooling/native/piano-policy-agent/test-piano-policy-agent.py': 249,
    'tooling/pool/test-pool-recovery-invariants.py': 190,
    'package/NativeRamBlock/Test/run-tests.sh': 172,
    'tooling/k27/test-cs-native4k.sh': 168,
    # Whole-collection kext import check: builds every native kext's object (cold ~70 s on the development Mac).
    'tooling/k27/test-kext-imports-collection.py': 90,
    'package/NativeUfs/tests/run-tests.sh': 120,
    'package/PianoAudio/tests/run-audio-host.sh': 102,
    'tooling/w49-ultimate-installer/tests/test_aqua_deploy.py': 102,
    'tooling/k273/test-esp-split.py': 73,
    'package/PianoPower/tests/mipps_host.cpp': 67,
    'tooling/userland/test-passd-policy.py': 66,
    'tooling/native/piano-usbnet-address/test_piano_usbnet_address.py': 55,
    'tooling/native/piano-monitor-app/Feedback/tests/run-feedback-host.sh': 40,
    'tooling/native/piano-monitor-app/tests/run-monitor-app-host.sh': 55,
    'tooling/native/piano-monitor-app/TouchLock/tests/run-touchlock-host.sh': 13,
    'tooling/native/piano-monitor-app/test-smappservice-association.py': 20,
    'tooling/native/piano-monitor-app/FaceUnlock/tests/run-face-host.sh': 13,
    'tooling/native/piano-unlock/tests/run-unlock-host.sh': 50,
    'tooling/pool/test-pool-device.sh': 52,
    'tooling/native/test-usb-console-wait.py': 1,
}
SANITIZED_SHELL_SUITES = {'package/common/tests/run.sh', 'package/include/tests/run.sh'}
TIMEOUT = int(os.environ.get('SELFTEST_TIMEOUT', '600'))
TERMINATION_GRACE = 1
# sysexits' EX_TEMPFAIL: the suite measured the host, found it too slow for its time limits and gives no verdict
# (run-anehelper-host.sh). It runs once more when nothing else does; a second one without a verdict is a failure.
VOID_STATUS = 75
TEST_TIMEOUTS = {
    # The estimates above already exceed the shared 600-s limit for these suites; allow their measured standalone work
    # to finish instead of encoding a guaranteed timeout in the full-suite runner.
    'tooling/persist/test-k273-only.py': 1500,
    'tooling/persist/test-persist.py': 1200,
    'tooling/persist/test-full-rollback.py': 1800,
    CHARGE_HOST_TESTS: 1200,
    A830_HOST_TESTS: 1200,
    VIDEO_HOST_TESTS: 900,
    'package/NativeRamBlock/Test/run-tests.sh': 1500,
    'package/NativeUfs/tests/run-tests.sh': 1500,
    # Measured standalone on 2026-12-29: 505.7 s standalone, >1200 s under 12-job full-suite load; match checks.yml's 2400 s.
    'tooling/w49-ultimate-installer/tests/test_pad_install.py': 2400,
    # Measured standalone on 2026-12-10: 467.6 s; the shared 600 s limit expired under full-suite load.
    CAMERA_HOST_TESTS: 1200,
    # 67 s standalone on the development Mac on 2026-12-10, where test-persist.py takes 118 s (708 s here): near the limit under load.
    'tooling/persist/test-memory-plan-pair.py': 1200,
    # Measured standalone under host load on 2026-12-17: 525 s; give headroom above the shared 600 s limit under full-suite load.
    'tooling/native/piano-gpubench/test-headroom-run.py': 1200,
    # Measured standalone under host load on 2026-12-17: 670 s; give headroom above the shared 600 s limit under full-suite load.
    'tooling/userland/test-stage.py': 1800,
    # Measured on 2027-01-02 beside two release builds: 1026 s, of them 159 s of work; the rest are its windows' own times, 32 faults long.
    'tooling/native/piano-osk/tests/run-osk-host.sh': 1800,
}
PY_RE = re.compile(r'^tooling/k27/tests/appledouble4\.py$|(^|/)(test[-_][^/]*\.py|run-[^/]*(?:tests?|-host)\.py)$')
SH_RE = re.compile(r'(^|/)(test-[^/]*\.sh|run-tests\.sh|run-[^/]*-host\.sh|tests/run\.sh)$')
C_RE = re.compile(r'^package/.*/tests/[^/]+\.(c|cc|cpp)$')
# a build line in the first lines of a host test: `c++ ... -o /tmp/NAME && /tmp/NAME [args]`
BUILD_RE = re.compile(
    r'((?:xcrun\s+)?(?:c\+\+|clang\+\+|clang|cc)\s+[^\n]*?-o\s+'
    r'(?P<output>\S+)\s*&&\s*(?P<run>(?P=output))(?=\s|$)[^\n]*)'
)
# A failing line of the suites here: `FAIL what`, `FAIL: test (module)`, `ERROR: ...`, `not ok 3`, `x.c:3:1: error: ...`, `AssertionError: ...`
FAILING_LINE = re.compile(r'^\s*(?:FAIL(?:ED|URE)?|ERROR|not ok)\b|\berror: |^\s*[\w.]*(?:Error|Exception|Expired): ')
INVALID_XML = re.compile(r'[^\x09\x0a\x0d\x20-\ud7ff\ue000-\ufffd\U00010000-\U0010ffff]')


def tracked():
    out = subprocess.check_output(['git', '-C', str(ROOT), 'ls-files', '-z', '--',
                                   'package', 'tooling', 'firmware', 'scripts', 'tests', 'userland', 'userspace'], env=GIT_ENV)
    return [os.fsdecode(p) for p in out.split(b'\0') if p]


def read_list(file):
    entries = {}
    if file.exists():
        for line in file.read_text().splitlines():
            line = line.strip()
            if not line or line.startswith('#'):
                continue
            path, _, why = line.partition('#')
            entries[path.strip()] = why.strip() or 'no reason given'
    return entries


def load_skips():
    skips = read_list(SKIP_FILE)
    if sys.platform != 'darwin':
        skips.update({path: f'MAC: {why}' for path, why in read_list(MAC_FILE).items()})
    return skips


def active_skips():
    # A HEADER entry describes the old standalone command in a source comment.
    # Use the new recipe only where it generates that header in its own TMPDIR.
    return {path: why for path, why in load_skips().items()
            if not (inventory and inventory.NATIVE.get(path) in ('PianoDpu', 'NativeGopDisplay')
                    and why.startswith('HEADER:') and 'PanelTables.h' in why)}


def runtime_skip(output):
    """A successful test may explicitly report unavailable optional input; never count that as a pass."""
    reasons = []
    for line in output.splitlines():
        if match := re.match(r'^\s*SKIP(?:PED)?(?:[:\s]+|$)(.*)', line, re.I):
            reasons.append(match[1].strip() or 'unspecified skip')
        # Nested runners prefix SKIP with a stage name. unittest and pytest
        # also return success for partial runs (and unittest for zero cases).
        elif re.search(r'^\s*(?:OK \(.*\bskipped=[1-9]|Ran 0 tests?\b)|'
                       r':\s+SKIP(?:PED)?(?:[:\s]|$)|^\s*== .+ skips?:|\bcheck is skipped\b|'
                       r'\.\.\. skipped\b|\b[1-9]\d* skipped(?: in |,|$)', line, re.I):
            reasons.append(line)
    return ' | '.join(reasons)


def failure_excerpt(output, tail=25, most=40):
    """What the log shows of a failed test: its last lines, and before them the failing lines that stand further up. A suite with
    hundreds of checks ends in a count, and the public report has no output at all, so the case itself was in neither."""
    lines = output.strip().splitlines()
    early = [f'line {n}: {line.strip()[:1000]}' for n, line in enumerate(lines[:-tail], 1) if FAILING_LINE.search(line)]
    if len(early) > most:
        early[most:] = [f'... and {len(early) - most} more failing lines']
    return early + (['...'] if early else []) + lines[-tail:]


def split_shards(tests, count):
    """Splits tests into `count` shards of about equal estimated time and returns them with their loads in seconds.
    By falling estimate, ties by path, each test joins the shard with the least estimated time so far. The input order plays
    no part, so every shard of a run computes the same split."""
    load = [0] * count
    shards = [[] for _ in range(count)]
    for test in sorted(tests, key=lambda test: (-ESTIMATED_SECONDS.get(test[1], 0), test[1])):
        i = load.index(min(load))
        load[i] += max(1, ESTIMATED_SECONDS.get(test[1], 0))
        shards[i].append(test)
    return shards, load


def build_line(path):
    head = '\n'.join((ROOT / path).read_text(errors='replace').splitlines()[:80])
    m = BUILD_RE.search(head)
    if not m:
        return None
    line = m.group(1).strip()
    line = re.sub(r'\s*\[[^\]]*\]\s*$', '', line)          # `[v]`-style optional argument notes
    line = line.rstrip(' */\\')
    return line


def collect(only, skips):
    tests, unrunnable = [], []
    for p in tracked():
        if only and not any(pattern in p for pattern in only):
            continue
        standalone = p.startswith(('package/', 'tooling/', 'firmware/', 'scripts/', 'tests/'))
        if inventory and p in inventory.NATIVE:
            tests.append(('native', p, None))
        elif inventory and p in inventory.SHELL:
            tests.append(('sh', p, inventory.SHELL[p]))
        elif inventory and p in inventory.UNITTEST:
            tests.append(('unit', p, None))
        elif inventory and p in inventory.PYTHON:
            tests.append(('py', p, None))
        elif standalone and PY_RE.search(p):
            tests.append(('py', p, None))
        elif standalone and SH_RE.search(p):
            tests.append(('sh', p, None))
        elif C_RE.match(p):
            line = build_line(p)
            if line or p in skips:
                tests.append(('c', p, line))
            elif (re.search(r'(_host|^test_)', Path(p).stem)
                  or re.search(r'\bmain\s*\(', (ROOT / p).read_text(errors='replace'))):
                unrunnable.append(p)
        elif (re.search(r'/(?:tests?|Test)/.*\.(?:c|cc|cpp|cxx|mm|m)$', p)
              and re.search(r'\bmain\s*\(', (ROOT / p).read_text(errors='replace'))):
            unrunnable.append(p)
        elif re.search(r'/(?:test[-_].*|run-.*-host)\.(?:py|sh)$', p):
            unrunnable.append(p)
    # An audited source outside standalone discovery can still name its
    # enclosing suite, or state the prerequisite that prevents a public run.
    for path in unrunnable:
        if path in skips:
            tests.append(('member', path, None))
    return tests, [p for p in unrunnable if p not in skips]


def env_for(home, tmp):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('GIT_', 'PIANO_', 'TURNIP_', 'K27_', 'K273_', 'KC_'))}
    env['HOME'] = home
    env['TMPDIR'] = tmp
    env['PYTHONDONTWRITEBYTECODE'] = '1'
    return env


class SuiteProcesses:
    def __init__(self):
        self.lock = threading.Lock()
        self.active = set()
        self.stopped = False

    @staticmethod
    def signal_group(process, sig):
        if process.returncode is not None:
            return False
        try:
            os.killpg(process.pid, sig)
        except ProcessLookupError:
            return False
        except PermissionError:
            # macOS can return EPERM once only zombies remain in the group.
            if process.poll() is None:
                raise
            return False
        return True

    def stop(self):
        with self.lock:
            self.stopped = True
            for process in self.active:
                self.signal_group(process, signal.SIGKILL)

    def run(self, cmd, cwd, env, timeout):
        # A suite can leave subprocesses behind even when its own process has exited.
        with self.lock:
            if self.stopped:
                return subprocess.CompletedProcess(cmd, 1, '', 'interrupted before launch')
            process = subprocess.Popen(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE, encoding='utf-8', errors='replace', start_new_session=True)
            self.active.add(process)
        try:
            with process:
                try:
                    stdout, stderr = process.communicate(timeout=timeout)
                except subprocess.TimeoutExpired:
                    with self.lock:
                        terminating = not self.stopped and self.signal_group(process, signal.SIGTERM)
                    if terminating:
                        # Give the whole group time to clean up before reaping its leader.
                        time.sleep(TERMINATION_GRACE)
                        with self.lock:
                            if not self.stopped:
                                self.signal_group(process, signal.SIGKILL)
                    raise
            return subprocess.CompletedProcess(cmd, process.returncode, stdout, stderr)
        finally:
            with self.lock:
                self.active.remove(process)


def run_one(kind, path, line, subjob_limit=1, processes=None):
    start = time.monotonic()
    with tempfile.TemporaryDirectory(prefix='selftest-') as tmp:
        home = os.path.join(tmp, 'home'); os.mkdir(home)
        env = env_for(home, tmp)
        full = ROOT / path
        if path == A830_HOST_TESTS:
            cmd, cwd = [sys.executable, str(ROOT / 'scripts/ci/adreno830-host.py'), tmp], ROOT
        elif kind == 'native':
            cmd, cwd = [sys.executable, str(ROOT / 'scripts/ci/host_inventory.py'), path, tmp], ROOT
        elif kind == 'unit':
            cmd, cwd = [sys.executable, '-m', 'unittest', 'discover', '-s', str(full.parent), '-p', full.name], ROOT
            if path == inventory.MOVIE:
                # The file-only probe takes synthetic movies. Without ffmpeg
                # let unittest report its own skip and the missing input.
                env.pop('CAM_APPS_TEST_BIN', None)
                ffmpeg = shutil.which('ffmpeg')
                if ffmpeg:
                    env.update(CAM_APPS_FFMPEG=ffmpeg, CAM_APPS_TEST_BIN=os.path.join(tmp, 'inspect'))
                    cmd = ['bash', '-ec', 'bash "$1" "$CAM_APPS_TEST_BIN"; shift; exec "$@"',
                           'movie-fixture', str(full.parents[1] / 'build.sh'), *cmd]
        elif kind == 'py':
            cmd, cwd = [sys.executable, str(full)], ROOT
        elif kind == 'sh':
            cmd, cwd = ['bash', str(full)], ROOT
            if line:  # Wrapper-specific output directory variable
                env[line] = tmp
            if path in SANITIZED_SHELL_SUITES:
                cmd.append('--sanitize')
            if path in PARALLEL_SHELL_SUITES:
                env['SELFTEST_SUBJOB_LIMIT'] = str(subjob_limit)
        else:
            out = os.path.join(tmp, 'bin')
            os.mkdir(out)
            # Relocate each use of the executable, including later invocations and fixture builders.
            output = BUILD_RE.search(line)['output']
            exe = shlex.quote(os.path.join(out, os.path.basename(output)))
            line = re.sub(r'(?<!\S)' + re.escape(output) + r'(?=$|[\s;&|)])', lambda _: exe, line)
            cmd, cwd = ['bash', '-c', line], full.parent
        timeout = max(TEST_TIMEOUTS.get(path, 0), TIMEOUT)
        try:
            r = (processes or SuiteProcesses()).run(cmd, cwd, env, timeout)
            ok, output = None if r.returncode == VOID_STATUS else r.returncode == 0, (r.stdout + r.stderr)
        except subprocess.TimeoutExpired as e:
            partial = b'\n'.join(stream for stream in (e.stdout, e.stderr) if stream)
            ok, output = False, f'timeout after {timeout} s\n' + partial.decode('utf-8', errors='replace')
    return path, ok, time.monotonic() - start, output


def write_junit(path, results, skipped, name='self-tests', *, public=False):
    suite = ElementTree.Element('testsuite', name=name, tests=str(len(results) + len(skipped)),
                                failures=str(sum(not ok for _, ok, _, _ in results)))
    suite.set('skipped', str(len(skipped) + sum(bool(ok and runtime_skip(out)) for _, ok, _, out in results)))
    for test, ok, secs, output in results:
        case = ElementTree.SubElement(suite, 'testcase', classname='selftest',
                                      name=INVALID_XML.sub('\ufffd', test), time=f'{secs:.1f}')
        if not ok:
            failure = ElementTree.SubElement(case, 'failure', message='failed')
            if not public:
                failure.text = INVALID_XML.sub('\ufffd', output[-20000:])
        elif reason := runtime_skip(output):
            ElementTree.SubElement(case, 'skipped', message='runtime skip' if public else INVALID_XML.sub('\ufffd', reason))
    for test, reason in skipped:
        case = ElementTree.SubElement(suite, 'testcase', classname='selftest', name=INVALID_XML.sub('\ufffd', test))
        ElementTree.SubElement(case, 'skipped', message=INVALID_XML.sub('\ufffd', reason))
    ElementTree.ElementTree(suite).write(path, encoding='utf-8', xml_declaration=True)


def release_plan(base):
    import release_graph
    from unittest.mock import patch
    skips = active_skips()
    tests, missing = collect(None, skips)
    paths = [p for _, p, _ in tests]
    with patch.dict(os.environ, GIT_ENV, clear=True):
        return release_graph.plan(ROOT, base, paths, skips, missing, inventory)


def save_coverage(path, plan, results):
    import release_graph
    statuses = {p: 'fail' if not ok else 'skip' if runtime_skip(output) else 'pass'
                for p, ok, _, output in results}
    Path(path).write_bytes(release_graph.canonical({'plan': plan, 'results': statuses}))
    for name in plan['newly_skipped']:
        print('changed exclusion:', name)
    print(f"Public T1 plan {plan['keys']['pair']} · {len(plan['selected'])} selected, "
          f"{len(plan['excluded'])} documented exclusions, {len(plan['unregistered'])} unregistered, "
          f"{len(plan['unavailable'])} unavailable, {len(plan['obsolete'])} obsolete, "
          f"{len(plan['duplicates'])} copies")
    for name in plan['removed']:
        print('removed:', name)
    for name in plan['stale']:
        print('stale registration:', name)
    return bool(plan['stale'] or (plan['base'] and set(plan['changed']).intersection(plan['unregistered'])))


# 32 (one per thread) took 24 GB there, which its other services need too (2027-01-01).
BUILD_MACHINE_JOBS = 16


def main():
    cpu_count = os.cpu_count() or 2
    ap = argparse.ArgumentParser()
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--only', '--match', action='append', metavar='SUBSTR', help='select paths matching any supplied substring')
    ap.add_argument('--jobs', type=int, default=cpu_count)
    ap.add_argument('--junit')
    ap.add_argument('--coverage', help='write release selection and observed statuses, without test output')
    ap.add_argument('--since', help='base commit for release selection (default: all)')
    ap.add_argument('--shard', metavar='I/N', help='run shard I of a split into N shards of about equal estimated time')
    a = ap.parse_args()
    if a.jobs < 1:
        ap.error('--jobs must be at least 1')
    shard = None
    if a.shard:
        m = re.fullmatch(r'([1-9][0-9]*)/([1-9][0-9]*)', a.shard)
        if not m or int(m[1]) > int(m[2]):
            ap.error('--shard takes I/N with 1 <= I <= N')
        shard = int(m[1]), int(m[2])
    plan = release_plan(a.since) if a.coverage else None
    skips = active_skips()
    tests, unrunnable = collect(a.only, skips)
    stale = sorted((set(skips) | set(read_list(MAC_FILE))) - {p for _, p, _ in tests}) if not a.only else []
    stale_message = 'skip entries that name no test any more: ' + ', '.join(stale) if stale else ''
    label = ''
    if shard:
        # The split is taken over the whole list, never over what --only selected, so a shard can be rerun alone.
        parts, load = split_shards(collect(None, skips)[0], shard[1])
        mine = {p for _, p, _ in parts[shard[0] - 1]}
        tests = [t for t in tests if t[1] in mine]
        # These are outside the scheduler. Give their diagnostics to one shard.
        if shard[0] != 1:
            unrunnable = []
        label = f'shard {shard[0]}/{shard[1]} ({load[shard[0] - 1]} s estimated): '
    if unrunnable and inventory:
        details = plan
        if not details:
            import release_graph
            # An owner can be on another shard or outside the --only filter.
            all_tests, sources = collect(None, skips) if shard or a.only else (tests, unrunnable)
            names = [p for _, p, _ in all_tests]
            _, details = release_graph.resolve(ROOT, names, skips, sources, inventory)
        if a.list:
            for kind in ('suites', 'duplicates', 'unavailable', 'obsolete', 'references'):
                for path in sorted(details[kind].keys() & set(unrunnable)):
                    print(f'{kind} {path}  ({details[kind][path]})')
        unrunnable = sorted(set(unrunnable).intersection(details['unregistered']))
    run = [t for t in tests if t[1] not in skips]
    mac_only = read_list(MAC_FILE)
    if a.list:
        if shard:
            print(label.rstrip(': '))
        for kind, p, line in tests:
            print(f'{"skip" if p in skips else "run ":4} {kind:2} {p}' + (f'  ({skips[p]})' if p in skips else ''))
        for p in unrunnable:
            print(f'none    {p}  (no standalone recipe)')
        if stale_message:
            print(stale_message)
        return int(save_coverage(a.coverage, plan, [])) if plan else 0
    there = None if a.shard or a.junit or all(t[1] in mac_only for t in run) else elsewhere(
        ['python3', 'scripts/ci/self-tests.py', f'--jobs={BUILD_MACHINE_JOBS}', *(f'--only={text}' for text in a.only or ())])
    if there is not None:
        run = [t for t in run if t[1] in mac_only]
        print(f'on the build machine: {"failed" if there else "passed"}; {len(run)} tests that need macOS run here', flush=True)
    run.sort(key=lambda test: -ESTIMATED_SECONDS.get(test[1], 0))
    workers = min(a.jobs, len(run))
    parallel_suites = min(workers, sum(path in PARALLEL_SHELL_SUITES for _, path, _ in run))
    # Each active suite already has one slot. Divide any spare slots among the wrappers that can use them.
    subjob_limit = 1 + max(0, cpu_count - workers) // max(1, parallel_suites)
    results = []
    processes = SuiteProcesses()
    interrupted = 0

    void = []

    def report(path, ok, secs, output):
        results.append((path, ok, secs, output))
        reason = runtime_skip(output) if ok else ''
        print(f'{"SKIP" if reason else "PASS" if ok else "FAIL"} {secs:6.1f}s {path}', flush=True)
        if reason:
            print(f'    SKIP: {reason}', flush=True)
        elif not ok:
            print('    ' + '\n    '.join(failure_excerpt(output)), flush=True)

    def interrupt(signum, _frame):
        nonlocal interrupted
        if not interrupted:
            interrupted = signum
            raise KeyboardInterrupt

    handlers = {sig: signal.signal(sig, interrupt) for sig in (signal.SIGINT, signal.SIGTERM)}
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
            try:
                futures = [ex.submit(run_one, *t, subjob_limit, processes) for t in run]
                for f in concurrent.futures.as_completed(futures):
                    if f.result()[1] is None:
                        void.append(f.result()[0])
                        print(f'VOID {f.result()[2]:6.1f}s {void[-1]}: the host was too slow for a verdict; it runs again, alone, '
                              'after the others', flush=True)
                    else:
                        report(*f.result())
                for test in [t for t in run if t[1] in void]:
                    path, ok, secs, output = ex.submit(run_one, *test, cpu_count, processes).result()
                    report(path, bool(ok), secs, output)
            except BaseException:
                processes.stop()
                ex.shutdown(cancel_futures=True)
                raise
    except KeyboardInterrupt:
        if not interrupted:
            raise
        print(f'Interrupted by {signal.Signals(interrupted).name}', file=sys.stderr)
        return 128 + interrupted
    finally:
        for sig, handler in handlers.items():
            signal.signal(sig, handler)
    failed = [r for r in results if not r[1]]
    runtime_skipped = [r for r in results if r[1] and runtime_skip(r[3])]
    passed = len(results) - len(failed) - len(runtime_skipped)
    print(f'\n{label}{passed} passed, {len(failed)} failed, '
          f'{len(tests) - len(run) + len(runtime_skipped)} skipped '
          f'({len(tests) - len(run)} scripts/ci/self-tests.skip, {len(runtime_skipped)} runtime), '
          f'{len(unrunnable)} tests without a standalone recipe')
    for path in unrunnable:
        print(f'no standalone recipe or skip declaration: {path}')
    if stale_message:
        print(stale_message)
    if a.junit:
        write_junit(a.junit, results, [(p, skips[p]) for _, p, _ in tests if p in skips],
                    name=f'self-tests shard {shard[0]}/{shard[1]}' if shard else 'self-tests', public=bool(plan))
    if results:
        slowest = sorted(results, key=lambda result: (-result[2], result[0]))[:10]
        print(f'\nSlowest {len(slowest)} tests:')
        for path, _, secs, _ in slowest:
            print(f'{secs:6.1f}s {path}')
    registration_error = save_coverage(a.coverage, plan, results) if plan else False
    return int(bool(failed or there or registration_error))


if __name__ == '__main__':
    sys.exit(main())
