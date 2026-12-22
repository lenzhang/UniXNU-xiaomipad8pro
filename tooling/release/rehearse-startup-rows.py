#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Rehearse checksum-bound release apply and rollback on a macOS scratch root.

Pass the predecessor's live/staging, the successor's live directory, and its
composed rollback-userland/PAD directory. Use --startup-tests to point to the
pinned userland test-startup-jobs.py when it lives in another source checkout.
The scratch directory also serves as TMPDIR and the disk-budget accounting root.
"""
import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time

BUDGET_BYTES = 12_000_000_000
TIMEOUT = 900
PUBLICATION_CUTS = ('stage save previous', 'stage move active', 'stage publish')
STAGING = 'private/var/piano/userland'
STATE = 'private/var/db/piano-userland'
APP = 'Applications/PianoMonitor.app'
MIGRATED = 'Library/Preferences/com.unixnu.piano.startup-migrated'
HANDOFF = 'Library/Preferences/com.unixnu.piano.startup-transition'
ROTATION = 'com.unixnu.piano-rotated'
WIFI = 'com.unixnu.piano-wifi-supplicant'
SYSTEM = 'com.unixnu.piano-system-support'
AQUA = 'com.unixnu.piano-session-support'
LOGIN = 'com.unixnu.piano-loginwindow-support'
OTHER = 'com.example.unrelated'


CHECKPOINT = r'''#!/bin/sh
set -eu
event=$1
if [ "$event" = "${KILL_EVENT:-}" ] && mkdir "$KILL_MARKER" 2>/dev/null; then
    kill -KILL "$2"
    exit 0
fi
[ -n "${PROBE_REQUEST:-}" ] || exit 0
printf '%s\n' "$event" > "$PROBE_REQUEST"
IFS= read -r response < "$PROBE_RESPONSE"
[ "$response" = continue ]
'''

# The native checksum utility avoids starting Perl for each installed row.
# Keep shasum's interface for the release scripts and verify the published
# SHA256SUMS independently with the system shasum after every replay.
SHASUM = r'''#!/bin/sh
if [ "$1" = -a ] && [ "$2" = 256 ]; then
    if [ "$#" = 2 ]; then exec /sbin/sha256sum; fi
    if [ "$#" = 3 ]; then exec /sbin/sha256sum -- "$3"; fi
    if [ "$#" = 5 ] && [ "$3" = -c ] && [ "$4" = -s ]; then
        exec /sbin/sha256sum -c -- "$5" > /dev/null
    fi
fi
exec /usr/bin/shasum "$@"
'''

TRACE = r'''
installer_pid=$$
checkpoint() {
  [ -n "${PROBE_REQUEST:-}${KILL_EVENT:-}" ] || return 0
  "$PROBE_BIN/checkpoint" "$*" "$installer_pid" || exit 99
}
cut_path() {
  local last
  for last; do :; done
  case "$last" in
    "$R"/Library/Launch*/*.plist|"$R"/Applications/PianoMonitor.app|"$R$STARTUP_BIN"|"$R$STARTUP_LIST"|\
    "$STARTUP_TRANSITION"|"$STARTUP_CHOICES"|"$STARTUP_BACKUP"/paths|"$STARTUP_BACKUP"/*.plist|\
    "$STARTUP_RESTART"|"$STATE/receipt.tsv"|"$STATE/pending.tsv"|"$STATE/previous.tsv.new")
      checkpoint "$1 ${last#"$R"}" ;;
  esac
}
mv() { command mv "$@" && cut_path mv "$@"; }
rm() { command rm "$@" && cut_path rm "$@"; }
launchctl() {
  local code=0
  command launchctl "$@" || code=$?
  case "$1:$code" in
    bootout:0|bootstrap:0|disable:0|enable:0|kickstart:0) checkpoint "$*" ;;
  esac
  return "$code"
}
'''

# Use the shared launchd stand-in for bootstrap, path readback and teardown.
# ServiceManagement and LaunchServices return modeled results and execute no host jobs.
SM = r'''
  asuser)
    uid=$2
    case " $* " in
      *" --login-status "*) cat "$L/status.$uid" ;;
      *" --configure-login-items "*)
        shift 2
        while [ "$1" != --configure-login-items ]; do shift; done
        shift
        for name do
          case "$name" in *.plist) ;; *) continue ;; esac
          label=${name%.plist}
          test -f "$PIANO_USERLAND_ROOT/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/$name" || exit 66
          grep -qxF "$name status=1" "$L/status.$uid" || continue
          grep -qxF "gui/$uid/$label" "$L/disabled" && continue
          grep -qxF "gui/$uid/$label" "$L/loaded" && continue
          mkdir -p "$L/paths/gui/$uid"
          # launchd can name an agent's submitter instead of the bundled plist.
          # Model both forms in every replay.
          owner="/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/$name"
          case "$name" in *-rotated.plist|*-login-front.plist|*-slim-session.plist) owner='(submitted by smd.312)' ;; esac
          printf '%s\n' "$owner" > "$L/paths/gui/$uid/$label"
          printf '%s\n' "gui/$uid/$label" >> "$L/loaded"
        done
        echo main-disabled ;;
      *" --verify-login-items "*|*" --revert-login-items "*) exit 0 ;;
      *" /usr/bin/pgrep "*) exit 1 ;;
      *) exit 64 ;;
    esac ;;
  disable) target=$(printf '%s' "$2" | sed 's|^user/|gui/|')
    grep -qxF "$target" "$L/disabled" || printf '%s\n' "$target" >> "$L/disabled" ;;
  enable) target=$(printf '%s' "$2" | sed 's|^user/|gui/|')
    awk -v path="$target" '$0 != path' "$L/disabled" > "$L/disabled.next"
    mv "$L/disabled.next" "$L/disabled"
    grep -qxF "$target" "$L/enabled" || printf '%s\n' "$target" >> "$L/enabled" ;;
'''

def cmd(args, **kwargs):
    return subprocess.run(args, check=True, timeout=TIMEOUT, **kwargs)

def content_digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()

def write(path, data, mode=0o644):
    return fixtures.write(path, data, mode)

def clone(src, dest):
    cmd(['/bin/cp', '-cRp', src, dest], stdout=subprocess.DEVNULL)

def rows(stage_dir):
    return [line.split('\t') for line in (stage_dir / 'manifest.tsv').read_text().splitlines()
            if line and not line.startswith('#')]

def rig(directory, *, snapshot=None, loose=False):
    directory.mkdir(parents=True, exist_ok=True)
    if snapshot:
        cmd(['/bin/cp', '-cRp', snapshot / 'root', snapshot / 'launchd', directory],
            stdout=subprocess.DEVNULL)
    else:
        for name in ('root/dev', 'root/private/var/run', 'launchd'):
            (directory / name).mkdir(parents=True)
        write(directory / 'root/dev/console', '')
        write(directory / 'launchd/loaded', f'gui/0\ngui/501\nuser/501\nsystem/{OTHER}\n')
        write(directory / 'launchd/status.501',
              'com.unixnu.piano-camera-default.plist status=2\n'
              'com.unixnu.piano-aerial-idle-still.plist status=0\n'
              'com.unixnu.piano-coreimage-compat.plist status=1\n'
              'com.unixnu.piano-coreimage-restore.plist status=1\n'
              'com.unixnu.piano-login-front.plist status=1\n'
              'com.unixnu.piano-slim-session.plist status=1\n'
              f'{ROTATION}.plist status={0 if loose else 1}\n')
        write(directory / 'launchd/disabled', '' if loose else f'gui/501/{ROTATION}\n')
        write(directory / f'root/Library/LaunchDaemons/{OTHER}.plist', fixtures.job_plist(OTHER, ['/usr/bin/true']))
    fit = dict(os.environ, PATH=f'{SCRATCH / "probe-bin"}:{os.environ["PATH"]}',
               LAUNCHD=str(directory / 'launchd'), PIANO_USERLAND_ROOT=str(directory / 'root'),
               PROBE_BIN=str(SCRATCH / 'probe-bin'), PIANO_USERLAND_NOCHOWN='1',
               PIANO_BOOT_QUIET_NO_ROOT='1', PIANO_TEST_NO_REAL_DEVICE='1')
    return fit

def wait_install(directory, status, output):
    deadline = time.monotonic() + TIMEOUT
    with (directory / 'root' / STATE / 'install.lock').open('rb') as stream:
        while time.monotonic() < deadline:
            try:
                fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                time.sleep(.05)
        else:
            raise AssertionError(f'{directory}: install lock still held')
    log = (directory / 'root' / STATE / 'live.log').read_text()
    assert status == 0, (directory, status, output, log[-5000:])
    assert '--live done: ok' in log and 'startup handoff complete' in log, (directory, log[-5000:])
    return log

def invoke(directory, env, wrapper, **extra):
    process = subprocess.run(['/bin/sh', wrapper], env=env | extra, text=True, capture_output=True, timeout=TIMEOUT)
    return wait_install(directory, process.returncode, process.stdout + process.stderr)

def verify(directory, wanted_stage, *, forward, retirements, prior, loose=False, sums=None):
    root = directory / 'root'
    active = root / STAGING
    assert (active / 'SHA256SUMS').read_bytes() == (sums or (wanted_stage / 'SHA256SUMS').read_bytes()), directory
    assert (root / (STAGING + '.prev') / 'SHA256SUMS').read_bytes() == (prior / 'SHA256SUMS').read_bytes(), directory
    cmd(['/usr/bin/shasum', '-a', '256', '-c', '-s', 'SHA256SUMS'], cwd=active)
    for _, kind, _, mode, _, _, checksum, staged, dest, _ in rows(wanted_stage):
        path = root / dest.lstrip('/')
        actual = stage.sha(os.readlink(path).encode()) if kind == 'link' else content_digest(path)
        assert checksum == actual, (directory, dest)
        assert f'{path.lstat().st_mode & 0o777:04o}' == mode, (directory, dest, mode)
    cmd(['/usr/bin/codesign', '--verify', '--strict', root / APP], capture_output=True)
    assert not (root / HANDOFF).exists(), directory
    loaded = set((directory / 'launchd/loaded').read_text().splitlines())
    assert f'system/{OTHER}' in loaded and (root / f'Library/LaunchDaemons/{OTHER}.plist').is_file(), directory
    assert (f'system/{SYSTEM}' in loaded) == forward and (f'system/{WIFI}' in loaded) != forward, (directory, loaded)
    assert (f'gui/501/{AQUA}' in loaded) == forward and (f'gui/0/{LOGIN}' in loaded) == forward, (directory, loaded)
    assert all((root / p.lstrip('/')).exists() != forward for _, _, p in retirements), directory
    receipt = {line.split('\t')[8] for line in (root / STATE / 'receipt.tsv').read_text().splitlines()}
    assert receipt == {row[8] for row in rows(wanted_stage)}, (directory, receipt ^ {row[8] for row in rows(wanted_stage)})
    if forward:
        owner = boot_probe.probe_boot(root, 501)
        assert owner['com.unixnu.piano-camera-default'] == (False, True), (directory, owner)
        assert owner['com.unixnu.piano-aerial-idle-still'] == (False, True), (directory, owner)
        assert owner[ROTATION] == (loose, not loose), (directory, owner)
        assert (f'gui/501/{ROTATION}' in loaded) == loose, (directory, loaded)
    else:
        assert not (root / MIGRATED).exists(), directory
        disabled = (directory / 'launchd/disabled').read_text().splitlines()
        assert f'gui/501/{ROTATION}' in disabled
        assert 'gui/501/com.unixnu.piano-aerial-idle-still' in disabled
        assert 'gui/501/com.unixnu.piano-camera-default' not in disabled

def init_old(directory, old, *, loose=False):
    env = rig(directory, loose=loose)
    root = directory / 'root'
    active = root / STAGING
    active.parent.mkdir(parents=True)
    clone(old, active)
    result = subprocess.run(['/bin/sh', active / 'install.sh', '--live'], env=env, text=True, capture_output=True, timeout=TIMEOUT)
    (directory / 'seed.log').write_text(result.stdout + result.stderr)
    assert result.returncode == 0, (directory, result.stdout[-4500:], result.stderr)
    if loose:
        label = f'gui/501/{ROTATION}'
        path = f'/Library/LaunchAgents/{ROTATION}.plist'
        write(root / path.lstrip('/'), fixtures.job_plist(ROTATION, ['/usr/bin/true']))
        write(directory / 'launchd/paths' / label, path + '\n')
        with (directory / 'launchd/loaded').open('a') as stream:
            stream.write(label + '\n')
    return env

def replace_once(source, needle, replacement):
    if source.count(needle) != 1:
        raise ValueError(f'expected one instrumentation site for {needle!r}')
    return source.replace(needle, replacement, 1)


def instrument(src):
    src = replace_once(src, "trap '' HUP", "trap '' HUP\n" + TRACE)
    src = replace_once(src, 'sync-volume "$1"; }', 'sync-volume "$1" && checkpoint "sync ${1#"$R"}"; }')
    src = replace_once(src, 'exchange "$startup_monitor" "$R$MONITOR_APP" || return 1',
                      'exchange "$startup_monitor" "$R$MONITOR_APP" || return 1\n'
                      '    checkpoint "exchange $MONITOR_APP"')
    src = replace_once(src, ': > "$STATE/pending.tsv" || exit 1',
                      ': > "$STATE/pending.tsv" || exit 1\n  checkpoint "create ${STATE#"$R"}/pending.tsv" || exit 1')
    return src

def traced_wrapper(production, staging_dir, output, *, forward):
    output.mkdir(parents=True, exist_ok=True)
    archive = production.with_name('userland-update.tar')
    wrapper = production.read_text()
    traced_sums = None
    if forward:
        tree = {p.relative_to(staging_dir).as_posix(): (p.read_bytes(), p.stat().st_mode & 0o777)
                for p in staging_dir.rglob('*') if p.is_file()}
        script, mode = tree['install.sh']
        edited = instrument(script.decode()).encode()
        tree['install.sh'] = (edited, mode)
        sums, mode = tree['SHA256SUMS']
        traced_sums = sums.replace(stage.sha(script).encode(), stage.sha(edited).encode())
        assert traced_sums != sums
        tree['SHA256SUMS'] = (traced_sums, mode)
        data = stage.deterministic_tar(tree, 'userland')
        wrapper = replace_once(wrapper, content_digest(archive), stage.sha(data))
        write(output / archive.name, data)
    else:
        clone(archive, output / archive.name)
        installer = production.with_name('install-rollback.sh')
        edited = write(output / installer.name, instrument(installer.read_text()))
        wrapper = replace_once(wrapper, content_digest(installer), content_digest(edited))
    for ren, label in [('mv "$S.prev" "$work/previous"', 'stage save previous'),
                       ('mv "$S" "$S.prev"', 'stage move active'),
                       ('mv "$work/new" "$S"', 'stage publish')]:
        marker = f' && "$PROBE_BIN/checkpoint" "{label}" "$$"'
        if ren not in wrapper:
            raise ValueError(f'missing publisher instrumentation site for {ren!r}')
        wrapper = wrapper.replace(ren, ren + marker, 1)
    return write(output / 'apply-update.sh', wrapper, 0o755), traced_sums


class ReplayBudget:
    def __init__(self, scratch, limit=BUDGET_BYTES):
        self.scratch = scratch
        self.limit = limit
        self.high_water = 0
        self.count = 0
        self.active = False

    def check(self, *, report=False):
        # Use the dedicated volume's accounting so a disappearing test
        # file cannot interrupt the budget check. Clones share disk blocks.
        size = self.used_bytes()
        self.high_water = max(self.high_water, size)
        if report or size > self.limit:
            print(f'budget after {self.count} replays: {size} bytes, highest check {self.high_water} bytes',
                  flush=True)
        if size > self.limit:
            raise RuntimeError(f'{self.scratch} exceeds the {self.limit}-byte budget')

    def used_bytes(self):
        volume = os.statvfs(self.scratch)
        return (volume.f_blocks - volume.f_bfree) * volume.f_frsize

    @contextmanager
    def root(self, parent):
        if self.active:
            raise RuntimeError('a replay root is already active')
        self.check()
        self.active = True
        try:
            with tempfile.TemporaryDirectory(prefix='replay-', dir=parent) as directory:
                try:
                    yield Path(directory)
                finally:
                    self.check()
        finally:
            self.active = False
        self.count += 1
        self.check(report=self.count % 50 == 0)


def lock_is_free(directory):
    try:
        with (directory / 'root' / STATE / 'install.lock').open('rb') as stream:
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return True
    except BlockingIOError:
        return False


def trace(directory, env, wrapper, on_cut):
    request, response = directory / 'request', directory / 'response'
    os.mkfifo(request, 0o600)
    os.mkfifo(response, 0o600)
    # Keep both ends open while the wrapper runs. One checkpoint sends one
    # event and blocks until the parent finishes its replay.
    read_fd = os.open(request, os.O_RDWR)
    write_fd = os.open(response, os.O_RDWR)
    deadline = time.monotonic() + TIMEOUT
    events = []
    try:
        with (directory / 'wrapper.log').open('w+') as output:
            process = subprocess.Popen(['/bin/sh', wrapper], stdout=output, stderr=output,
                                       env=env | dict(PROBE_REQUEST=str(request), PROBE_RESPONSE=str(response)))
            while time.monotonic() < deadline:
                if select.select([read_fd], [], [], 0.05)[0]:
                    raw = os.read(read_fd, 4096)
                    if raw.count(b'\n') != 1 or not raw.endswith(b'\n'):
                        raise RuntimeError(f'invalid checkpoint record: {raw!r}')
                    event = raw[:-1].decode().replace(str(directory / 'root'), '')
                    events.append(event)
                    on_cut(len(events), event)
                    os.write(write_fd, b'continue\n')
                    deadline = time.monotonic() + TIMEOUT
                elif process.poll() is not None and lock_is_free(directory):
                    output.seek(0)
                    wait_install(directory, process.returncode, output.read())
                    return events
            raise TimeoutError(f'trace did not finish in {TIMEOUT}s: {directory}')
    finally:
        os.close(read_fd)
        os.close(write_fd)


def check_boot(root, retirements):
    cmd(['/usr/bin/codesign', '--verify', '--strict', root / APP], capture_output=True)
    ownership = boot_probe.probe_boot(root, 501)
    supervisors = {'system': f'LaunchDaemons/{SYSTEM}', 'aqua': f'LaunchAgents/{AQUA}',
                   'loginwindow': f'LaunchAgents/{LOGIN}'}
    assert {label for _, label, _ in retirements} - ownership.keys() == {
        'com.unixnu.piano-coreimage-compat', 'com.unixnu.piano-camera-grab'}
    for scope, label, _ in retirements:
        if label in ownership and ownership[label] == (False, False):
            assert (root / f'Library/{supervisors[scope]}.plist').is_file(), (root, label)
            assert (root / 'usr/local/libexec/PianoSupport').is_file(), (root, label)


def replay_cut(work, snapshot, event, production, wanted, options, budget):
    env = rig(work, snapshot=snapshot)
    budget.check()
    root = work / 'root'
    check_boot(root, options['retirements'])
    active = root / STAGING
    if options['forward'] and (active / 'release-startup-retirements.tsv').is_file():
        # Restore the release installer and its checksum in the traced stage
        # so the unmodified wrapper can recognize a completed publication.
        shutil.copyfile(wanted / 'install.sh', active / 'install.sh')
        shutil.copyfile(wanted / 'SHA256SUMS', active / 'SHA256SUMS')
    if event in PUBLICATION_CUTS:
        invoke(work, env, production)
    else:
        resume_installer(work, env, production, wanted, forward=options['forward'])
    verify(work, wanted, **options)


def rollback_target(active, wanted):
    sums = (wanted / 'SHA256SUMS').read_bytes()
    matches = [pin.parent.parent for pin in active.parent.glob('.piano-update.*/new/SHA256SUMS')
               if pin.read_bytes() == sums and (pin.parent.parent / 'publish.sh').is_file()]
    if len(matches) != 1:
        raise ValueError(f'expected one verified rollback target beside {active}, found {matches}')
    return matches[0]


def resume_installer(work, env, production, wanted, *, forward):
    root = work / 'root'
    active = root / STAGING
    # At installer cuts, the coordinator has already verified and unpacked
    # the archive. Retry the same worker against that frozen target, then
    # run the coordinator's publisher for rollback.
    if forward:
        result = cmd(['/bin/sh', active / 'install.sh', '--live'], env=env, capture_output=True, text=True)
    else:
        update = rollback_target(active, wanted)
        lock = root / STATE / 'install.lock'
        result = cmd(['/bin/sh', '-ec',
                      'exec 9>> "$1"\n/usr/bin/lockf -s -t 0 9\n'
                      'export PIANO_USERLAND_LOCK_HELD="$1" PIANO_USERLAND_STAGE="$2/new"\n'
                      '/bin/sh "$3" --live\n/bin/sh "$2/publish.sh" "$4" "$2"',
                      'replay-rollback', lock, update, production.with_name('install-rollback.sh'), active],
                     env=env, capture_output=True, text=True)
    assert '--live done: ok' in result.stdout, (work, result.stdout[-5000:], result.stderr[-5000:])


def failure_state(directory):
    root = directory / 'root'
    state = root / STATE
    active = root / STAGING
    paths = {'active': active / 'SHA256SUMS', 'previous': active.with_name('userland.prev') / 'SHA256SUMS',
             'receipt': state / 'receipt.tsv', 'pending': state / 'pending.tsv',
             'transition': root / HANDOFF, 'migrated': root / MIGRATED}
    pins = {}
    for name, path in paths.items():
        try:
            pins[name] = content_digest(path)
        except OSError as error:
            pins[name] = error.strerror
    details = {'pins': pins, 'work_directories': sorted(p.name for p in active.parent.glob('.piano-update.*'))}
    for name, path in [('live_log', state / 'live.log'), ('loaded', directory / 'launchd/loaded')]:
        try:
            details[name] = path.read_text(errors='replace')[-5000:]
        except OSError as error:
            details[name] = error.strerror
    return details


def exercise_direction(label, forward, seed, production, wanted, prior, retirements, budget,
                       completed, completed_kills, kills_only, cuts=None, keep_going=False):
    direction = 'apply' if forward else 'rollback'
    options = dict(forward=forward, retirements=retirements, prior=prior)
    base = SCRATCH / direction
    snapshot = base / 'trace'
    wrapper, sums = traced_wrapper(production, wanted, base / 'bundle', forward=forward)
    kill_events = (f'bootout system/{WIFI if forward else SYSTEM}', 'exchange /' + APP, *PUBLICATION_CUTS)
    failures = []

    def on_cut(index, event):
        if cuts is not None and index not in cuts:
            return
        if index in completed:
            assert event == completed.pop(index), (label, direction, index, event)
            print(f'{label} {direction} cut {index}: PASS {event} [verified in prior run]', flush=True)
            return
        with budget.root(base) as work:
            try:
                replay_cut(work, snapshot, event, production, wanted, options, budget)
            except Exception as error:
                details = {'error': repr(error), 'cut_state': failure_state(snapshot),
                           'replay_state': failure_state(work)}
                if isinstance(error, (subprocess.CalledProcessError, subprocess.TimeoutExpired)):
                    details.update(stdout=str(error.stdout)[-5000:], stderr=str(error.stderr)[-5000:])
                print(f'{label} {direction} cut {index}: FAIL {event}', flush=True)
                print(f'cut failure state {json.dumps(details, sort_keys=True)}', flush=True)
                failures.append(index)
                if not keep_going:
                    raise
                return
        print(f'{label} {direction} cut {index}: PASS {event}', flush=True)

    for event in kill_events:
        if event in completed_kills:
            print(f'{label} {direction} SIGKILL: PASS {event} [verified in prior run]', flush=True)
            continue
        try:
            with budget.root(base) as work:
                env = rig(work, snapshot=seed)
                budget.check()
                marker = work / 'killed'
                log = invoke(work, env, wrapper, KILL_MARKER=str(marker), KILL_EVENT=event)
                assert marker.is_dir() and 'worker interrupted (137)' in log, (work, event, log[-5000:])
                verify(work, wanted, sums=sums, **options)
        except Exception:
            print(f'{label} {direction} SIGKILL: FAIL {event}', flush=True)
            raise
        print(f'{label} {direction} SIGKILL: PASS {event}', flush=True)

    if not kills_only:
        env = rig(snapshot, snapshot=seed)
        events = trace(snapshot, env, wrapper, on_cut)
        assert not any(cuts is None or index in cuts for index in completed), (label, direction, completed)
        assert cuts is None or cuts[-1] <= len(events), (label, direction, cuts, len(events))
        assert all(event in events for event in kill_events), (label, direction, kill_events, events)
        verify(snapshot, wanted, sums=sums, **options)
        count = len(events) if cuts is None else len(cuts)
        print(f'{label} {direction}: {count - len(failures)}/{count} selected cuts passed, '
              f'{len(events)} checkpoints traced, {len(kill_events)} SIGKILL recoveries', flush=True)
    shutil.rmtree(base)
    if failures:
        raise AssertionError(f'{label} {direction}: failed cuts {failures}')


def exercise(args, scratch):
    global SCRATCH, fixtures, stage, boot_probe
    SCRATCH = scratch
    sys.path.insert(0, str(args.startup_tests.parent))
    spec = importlib.util.spec_from_file_location('startup_fixtures', args.startup_tests)
    startup = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(startup)
    fixtures, stage = startup.fixtures, startup.stage
    write(scratch / 'probe-bin/checkpoint', CHECKPOINT, 0o755)
    ctl = fixtures.LAUNCHCTL.replace('  print)', SM + '  print)', 1)
    # Use the release selection's exact-path check in the mock launchd.
    ctl = replace_once(ctl, '  print) grep -qxF "$2" "$L/loaded" || exit 113 ;;', '''
  print) grep -qxF "$2" "$L/loaded" || exit 113
    if [ -f "$L/paths/$2" ]; then printf '\\tpath = %s\\n' "$(cat "$L/paths/$2")"; fi ;;''')
    ctl = replace_once(ctl, '    echo "$2/$label" >> "$L/loaded" ;;', '''
    mkdir -p "$L/paths/$2"
    printf '%s\\n' "${3#"$PIANO_USERLAND_ROOT"}" > "$L/paths/$2/$label"
    echo "$2/$label" >> "$L/loaded" ;;''')
    write(scratch / 'probe-bin/launchctl', ctl, 0o755)
    write(scratch / 'probe-bin/logger', '#!/bin/sh\nexit 0\n', 0o755)
    if Path('/sbin/sha256sum').is_file():
        write(scratch / 'probe-bin/shasum', SHASUM, 0o755)
    write(scratch / 'probe-bin/id',
          '#!/bin/sh\nif [ "$1" = -u ]; then echo 0; else exec /usr/bin/id "$@"; fi\n', 0o755)
    for stub in ('diskutil', 'nvram', 'mount', 'pmset', 'ifconfig', 'sudo'):
        write(scratch / 'probe-bin' / stub, '#!/bin/sh\nexit 1\n', 0o755)
    try:
        startup.StartupJobs.setUpClass()
        boot_probe = startup.StartupJobs()
        previous, new = args.previous, args.live / 'staging'
        apply, rollback = args.live / 'apply-update.sh', args.rollback / 'apply-update.sh'
        retirements = [line.split('\t') for line in (new / 'release-startup-retirements.tsv').read_text().splitlines()]
        budget = ReplayBudget(args.scratch)
        budget.check(report=True)
        old_seed, new_seed = scratch / 'old', scratch / 'new'
        init_old(old_seed, previous)
        clone(old_seed / 'root' / STAGING, old_seed / 'root' / (STAGING + '.prev'))
        env = rig(new_seed, snapshot=old_seed)
        invoke(new_seed, env, apply)
        verify(new_seed, new, forward=True, retirements=retirements, prior=previous)
        with tempfile.TemporaryDirectory(prefix='smoke-', dir=scratch) as directory:
            work = Path(directory)
            env = rig(work, snapshot=new_seed)
            invoke(work, env, rollback)
            verify(work, previous, forward=False, retirements=retirements, prior=new)
        with tempfile.TemporaryDirectory(prefix='loose-', dir=scratch) as directory:
            work = Path(directory)
            env = init_old(work, previous, loose=True)
            path = work / f'root/Library/LaunchAgents/{ROTATION}.plist'
            original = path.read_bytes()
            invoke(work, env, apply)
            verify(work, new, forward=True, retirements=retirements, prior=previous, loose=True)
            assert path.read_bytes() == original
        print(f'{args.label}: unmodified apply, rollback and unselected loose owner PASS', flush=True)
        completed, completed_kills = read_completed(args)
        if args.direction != 'rollback':
            exercise_direction(args.label, True, old_seed, apply, new, previous, retirements, budget,
                               completed['apply'], completed_kills['apply'], args.kills_only,
                               args.cuts, args.keep_going)
        if args.direction != 'apply':
            exercise_direction(args.label, False, new_seed, rollback, previous, new, retirements, budget,
                               completed['rollback'], completed_kills['rollback'], args.kills_only,
                               args.cuts, args.keep_going)
        budget.check(report=True)
    finally:
        startup.StartupJobs.doClassCleanups()


def read_completed(args):
    completed = {'apply': {}, 'rollback': {}}
    completed_kills = {'apply': set(), 'rollback': set()}
    artifacts = (args.previous / 'SHA256SUMS', args.live / 'userland-update.tar', args.live / 'apply-update.sh',
                 args.rollback / 'userland-update.tar', args.rollback / 'apply-update.sh',
                 args.rollback / 'install-rollback.sh')
    identity = 'release input SHA-256 ' + hashlib.sha256(
        ''.join(map(content_digest, artifacts)).encode()).hexdigest()
    print(identity, flush=True)
    if args.resume_log is not None:
        lines = args.resume_log.read_text().splitlines()
        if identity not in lines:
            raise ValueError(f'{args.resume_log}: the staged release input identity differs')
        for line in lines:
            for direction, kills in completed_kills.items():
                prefix = f'{args.label} {direction} SIGKILL: PASS '
                if line.startswith(prefix):
                    kills.add(line.removeprefix(prefix).removesuffix(' [verified in prior run]'))
            fields = line.split(' ', 5)
            if len(fields) != 6 or fields[0] != args.label or fields[1] not in completed:
                continue
            _, direction, kind, index, result, event = fields
            if kind == 'cut' and result == 'PASS':
                completed[direction][int(index.removesuffix(':'))] = event.removesuffix(' [verified in prior run]')
    return completed, completed_kills


def group_members(group):
    listing = subprocess.check_output(['/bin/ps', '-axo', 'pid=,ppid=,pgid=,stat=,comm='],
                                      text=True, timeout=15)
    return [line.strip() for line in listing.splitlines() if line.split()[2] == str(group)]


def supervise(command, env):
    # The watcher is in the worker's process group. The pipe closes even if
    # this Python process is killed, and the watcher kills the whole group.
    read_fd, lifetime = os.pipe()
    try:
        worker = subprocess.Popen(command, start_new_session=True, pass_fds=(read_fd,),
                                  env=env | {'REHEARSAL_WATCH_FD': str(read_fd)})
    finally:
        os.close(read_fd)
    print(f'rehearsal process group {worker.pid}', flush=True)
    try:
        return worker.wait()
    finally:
        os.close(lifetime)
        try:
            os.killpg(worker.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            # macOS answers EPERM when only exited members remain. A live
            # member is still caught by the drain check below.
            pass
        worker.wait()
        deadline = time.monotonic() + 5
        members = group_members(worker.pid)
        while members and time.monotonic() < deadline:
            time.sleep(0.05)
            members = group_members(worker.pid)
        print(f'rehearsal process group {worker.pid} remaining: {members}', flush=True)
        if members:
            raise RuntimeError(f'failed to drain rehearsal process group {worker.pid}')


def stop(signum, _frame):
    raise SystemExit(128 + signum)


def cut_range(text):
    first, dash, last = text.partition('-')
    try:
        start, end = int(first), int(last if dash else first)
        if 1 <= start <= end:
            return range(start, end + 1)
    except ValueError:
        pass
    raise argparse.ArgumentTypeError('expected a positive cut index or inclusive FIRST-LAST range')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--scratch', type=Path, required=True, help='directory on a disk capped at 12 GB')
    parser.add_argument('--startup-tests', type=Path, default=Path(__file__).resolve().parents[1] /
                        'userland/test-startup-jobs.py')
    parser.add_argument('--label', required=True)
    parser.add_argument('--direction', choices=('apply', 'rollback'),
                        help='limit the replay matrix to one direction')
    parser.add_argument('--cuts', type=cut_range, metavar='FIRST[-LAST]',
                        help='replay selected checkpoints in one direction while tracing the full sequence')
    parser.add_argument('--keep-going', action='store_true',
                        help='record cut failures and finish tracing the selected direction')
    parser.add_argument('--resume-log', type=Path,
                        help='reuse verified cuts from an earlier log for these exact kit inputs')
    parser.add_argument('--kills-only', action='store_true',
                        help='run the automatic SIGKILL recovery cases for both directions')
    parser.add_argument('previous', type=Path, help='predecessor live/staging directory')
    parser.add_argument('live', type=Path, help='successor live directory')
    parser.add_argument('rollback', type=Path, help='composed rollback-userland/PAD directory')
    args = parser.parse_args()
    if args.cuts is not None and (args.direction is None or args.kills_only):
        parser.error('--cuts requires --direction and conflicts with --kills-only')
    for name in ('scratch', 'startup_tests', 'previous', 'live', 'rollback'):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    watch_fd = os.environ.pop('REHEARSAL_WATCH_FD', None)
    if watch_fd is not None:
        fd = int(watch_fd)
        subprocess.Popen([sys.executable, '-c',
                          'import os, signal, sys; os.read(int(sys.argv[1]), 1); '
                          'os.killpg(os.getpgrp(), signal.SIGKILL)', watch_fd], pass_fds=(fd,))
        os.close(fd)
        exercise(args, Path(os.environ.pop('REHEARSAL_WORK')))
        return 0

    if sys.platform != 'darwin':
        parser.error('the rehearsal uses macOS codesign, lockf and APFS clones')
    volume = args.scratch.stat().st_dev
    capacity = os.statvfs(args.scratch)
    if capacity.f_blocks * capacity.f_frsize > BUDGET_BYTES:
        parser.error('--scratch must be on a volume of at most 12,000,000,000 bytes')
    for source in (args.previous, args.live, args.rollback):
        if source.is_relative_to(args.scratch) and source.stat().st_dev != volume:
            parser.error(f'nested volumes under --scratch bypass its budget: {source}')
    if not __debug__:
        parser.error('the rehearsal requires enabled Python assertions')
    for sig in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, stop)
    with tempfile.TemporaryDirectory(prefix='startup-rows-', dir=args.scratch) as work:
        env = dict(os.environ, TMPDIR=work, REHEARSAL_WORK=work, PYTHONDONTWRITEBYTECODE='1')
        return supervise([sys.executable, str(Path(__file__).resolve()), *sys.argv[1:]], env)


if __name__ == '__main__':
    sys.exit(main())
