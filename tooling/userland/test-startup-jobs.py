#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The startup layout of docs/startup-jobs.md: the task table, PianoHelper's supervision, and the installer's upgrade and rollback
between it and the two earlier layouts (the PianoSupport supervisor in /Library, one view job per task)."""
from concurrent.futures import ThreadPoolExecutor
import copy
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import signal
import subprocess
import tempfile
import time
import tomllib
from types import SimpleNamespace
import unittest

import stage

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
JOBS = HERE / 'startup-jobs'
def _pick_kit(local, public):
    return (local if subprocess.run(['git', '-C', str(ROOT), 'merge-base', '--is-ancestor', local, 'HEAD'],
                                    env=GIT_ENV, stderr=subprocess.DEVNULL).returncode == 0
            else public)


SUPERVISOR_KIT = _pick_kit('a0c924bea', '6f5d8bb68a88f37145ed5f65ef402e40719177f2')   # Step 3.6.94b, the installed line
VIEW_KIT = _pick_kit('c08e816ea', '1493f999f83c9658fda32f31fc4e73e70c8cf572')         # the one-job-per-task layout: 34 view plists
CONFIG = 'configs/userland.toml'
VIEW = '/private/var/ngpu/app-library'
SYSTEM_JOB = f'{VIEW}/LaunchDaemons/com.unixnu.piano-system.plist'
SESSION_JOB = f'{VIEW}/LaunchAgents/com.unixnu.piano-session.plist'
SHELL_JOB = f'{VIEW}/LaunchDaemons/com.unixnu.pianousb-shell.plist'
SLEEPD_JOB = f'{VIEW}/LaunchDaemons/com.unixnu.piano-sleepd.plist'
HEALTHY_JOB = f'{VIEW}/LaunchAgents/org.unixnu.piano.boot-healthy.plist'   # the boot guard's own job (unit piano-boot-switch)
HELPER = '/usr/local/libexec/PianoHelper'
OLD_HELPER = '/usr/local/libexec/PianoSupport'
SEED_JOB = '/Library/LaunchDaemons/org.droidvm.run.0.plist'
STATE = '/private/var/db/piano-userland'
MIGRATED = '/Library/Preferences/com.unixnu.piano.startup-migrated'
MONITOR = '/Applications/PianoMonitor.app'
AGENTS = MONITOR + '/Contents/Library/LaunchAgents'
FIRST_LOGIN = '/usr/local/libexec/piano-first-login'
OLD_PLISTS = {'system': '/Library/LaunchDaemons/com.unixnu.piano-system-support.plist',
              'aqua': '/Library/LaunchAgents/com.unixnu.piano-session-support.plist',
              'loginwindow': '/Library/LaunchAgents/com.unixnu.piano-loginwindow-support.plist'}
# Eight tasks the previous kit left unregistered for uid 501.
OFF = ['aerial-idle-still', 'camera-default', 'coreimage-restore', 'login-front', 'osk-watch', 'passd-policy', 'rotated', 'slim-session']
DELETED = {f'com.unixnu.piano-{name}' for name in ('aerial-idle-still', 'coreimage-restore', 'login-front', 'osk-first-boot')}
NEW = {   # tasks no earlier layout had
    'com.unixnu.piano-battery-history',
    'com.unixnu.piano-camera-activate',
    'com.unixnu.piano-pen',
    'com.unixnu.piano-icloud',
    'com.unixnu.piano-store-apps',
    'com.unixnu.piano-aned-helper',
    'com.unixnu.piano-update',
    'com.unixnu.piano-screen-sharing',
    'com.unixnu.piano-state',
    'com.unixnu.piano-thermald',
    'com.unixnu.piano-airdrop-defaults',
    'com.unixnu.piano-setup-pages',
    'com.unixnu.piano-securetoken',
    'com.unixnu.piano-account-agents',
    'com.unixnu.piano-computer-name',
    'com.unixnu.piano-touchid-boot',
    'com.unixnu.piano-update-notices',
    'com.unixnu.piano-panel-rate',
    'com.unixnu.piano-wallpaper-sync',
    'com.unixnu.piano-touchkeyboard-loginwindow',
    'com.unixnu.piano-touchkeyboard',
    'com.unixnu.piano-unlockd',
    'com.unixnu.piano-unlock-session',
}
FLAGS = {'AT_LOAD': 1, 'ONLY_ONCE': 2, 'ALWAYS': 4, 'ON_FAILURE': 8, 'QUEUE': 16, 'BOOT_ONLY': 32, 'RELAY': 64, 'SUPERVISED': 128}

spec = importlib.util.spec_from_file_location('stage_fixtures', HERE / 'test-stage.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)

# launchctl's stand-in learns the user session's commands: Piano Monitor's registration state is $LAUNCHD/status.UID, and every
# registration that macOS would announce goes to $LAUNCHD/announced.
SESSION = r'''
  asuser) uid=$2; shift 6
    case "$1 $2" in
      */PianoMonitor\ --login-status) cat "$L/status.$uid" ;;
      */PianoMonitor\ --configure-login-items) shift 2
        for job in main com.unixnu.piano-osk-watch.plist com.unixnu.piano-passd-policy.plist; do
          want=3; for name in "$@"; do [ "$name" != "$job" ] || want=1; done
          if [ "$want" = 1 ] && ! grep -qxF "$job status=1" "$L/status.$uid"; then echo "$job" >> "$L/announced"; fi
          grep -v "^$job " "$L/status.$uid" > "$L/status.new"; echo "$job status=$want" >> "$L/status.new"; mv "$L/status.new" "$L/status.$uid"
        done
        echo main-enabled ;;
      */PianoMonitor\ --verify-login-items) shift 2
        for name in "$@"; do
          grep -Eq "^$name status=[12]$" "$L/status.$uid" || { echo "Piano Monitor: $name registration status 3" >&2; exit 1; }
        done ;;
      */pgrep*) [ -e "$L/menu" ] ;;
      */pkill*) rm -f "$L/menu" ;;
      */open*) touch "$L/menu" ;;
      *) exit 64 ;;
    esac ;;
  print)'''

# Copy the whole tablet after every step that changes a startup definition or a record: what a power cut there leaves.
CUTPOINTS = r'''
installer_pid=$$
checkpoint() {
  [ -n "${CUTS:-}" ] || return 0
  printf '%s\n' "$*" >> "$CUTS/steps" || exit 99
  n=$(wc -l < "$CUTS/steps" | tr -d ' ')
  /bin/mkdir "$CUTS/$n" && /bin/cp -cpPR "$PIANO_USERLAND_ROOT" "$CUTS/$n/root" && /bin/cp -cpPR "$LAUNCHD" "$CUTS/$n/launchd" || exit 99
  if [ "${CUT_AT:-}" = "$n" ]; then kill -KILL "$installer_pid"; fi
}
cut_path() {
  local item
  for item; do
    case "$item" in
      "$R"/Library/Launch*/*|"$R$VIEW"/Launch*/*|"$STARTUP_CHOICES"|"$R$STARTUP_BIN"|"$STARTUP_PREVIOUS"|"$STATE/receipt.tsv"|\
      "$STATE"/login-items/done/*) checkpoint "$item"; return ;;
    esac
  done
}
mv() { command mv "$@" && cut_path "$@"; }
rm() { command rm "$@" && cut_path "$@"; }
cp() { command cp "$@" && cut_path "$@"; }
install() { command install "$@" && cut_path "$@"; }
'''


def git_file(commit, path):
    return subprocess.check_output(['git', 'show', f'{commit}:{path}'], env=GIT_ENV, cwd=ROOT, timeout=15)


def compile_program(src, dest, *flags):
    subprocess.run(['xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2', *flags, str(src), '-o', str(dest)], check=True, timeout=60)


def inventory(program):
    return [line.split('\t') for line in subprocess.check_output([program, 'inventory'], text=True, timeout=5).splitlines()]


def base_name(label):
    return label.removeprefix('com.unixnu.piano-')


class StartupJobs(unittest.TestCase):
    monitors = {}
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix='piano-startup-tests-')
        cls.addClassCleanup(temp.cleanup)
        cls.tmp = Path(temp.name).resolve()
        cls.scheduler, cls.helper = cls.tmp / 'scheduler', cls.tmp / 'PianoHelper'
        old = cls.tmp / 'supervisor-kit'
        old.mkdir()
        for name in ('PianoSupport.c', 'tasks.h', 'test-scheduler.c'):
            (old / name).write_bytes(git_file(SUPERVISOR_KIT, f'tooling/userland/startup-jobs/{name}'))
        cls.old_scheduler, cls.old_helper = old / 'scheduler', old / 'PianoSupport'
        probe = cls.tmp / 'boot-probe.c'
        probe.write_text(f'''
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
static const char *root;
static int rooted_stat(const char *path, struct stat *info) {{
    char full[4096];
    snprintf(full, sizeof(full), "%s%s", root, path);
    return lstat(full, info);
}}
static FILE *rooted_open(const char *path, const char *mode) {{
    char full[4096];
    snprintf(full, sizeof(full), "%s%s", root, path);
    return fopen(full, mode);
}}
#define lstat rooted_stat
#define fopen rooted_open
#define main helper_main
#include "{JOBS / 'PianoHelper.c'}"
#undef main
int main(int argc, char **argv) {{
    root = argv[1];
    return argc == 3 ? list_tasks((uid_t)strtoul(argv[2], NULL, 10)) : 1;
}}
''')
        cls.probe = cls.tmp / 'boot-probe'
        for job in [subprocess.Popen(['xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2', str(src), '-o', str(dest)]) for src, dest in (
                (JOBS / 'test-scheduler.c', cls.scheduler), (JOBS / 'PianoHelper.c', cls.helper), (probe, cls.probe),
                (old / 'test-scheduler.c', cls.old_scheduler), (old / 'PianoSupport.c', cls.old_helper))]:
            assert job.wait(timeout=60) == 0
        cls.old_config = tomllib.loads(git_file(SUPERVISOR_KIT, CONFIG).decode().replace('"@startup/', '"/Library/'))
        cls.plan = stage.load_manifest(ROOT / CONFIG)

    # ---- the task table ---------------------------------------------------------------------------------------------------

    def test_table_has_every_earlier_task_with_its_values(self):
        """Every row equals the supervisor's row or the launchd plist it came from; what differs is written down here."""
        rows = {}
        for scope, label, flags, throttle, stop, payload, legacy, path, env, out, err, *argv in inventory(self.scheduler):
            self.assertNotIn(label, rows)
            rows[label] = dict(scope=scope, flags=int(flags), throttle=int(throttle), stop=int(stop), payload=payload, legacy=legacy,
                               path=path, env=env, out=out, err=err, argv=argv)
        supervised = {}
        for scope, label, flags, throttle, interval, path, env, out, err, *argv in inventory(self.old_scheduler):
            self.assertEqual(interval, '0', label)
            # The supervisor's bits: 1 at load, 2 once, 4 always, 8 on failure, 32 queue.
            flags = int(flags)
            self.assertFalse(flags & 16, label)
            supervised[label] = dict(scope=scope, flags=(flags & 15) | (16 if flags & 32 else 0) | 128, throttle=int(throttle), path=path,
                                     env=env, out=out, err=err, argv=argv)
        self.assertEqual(set(supervised) - set(rows), DELETED)
        for label in sorted(set(supervised) & set(rows)):
            with self.subTest(task=label):
                row = {key: rows[label][key] for key in supervised[label]}
                want = dict(supervised[label])
                if label in ('com.unixnu.piano-airportd-kick', 'com.unixnu.piano-usbnet-address'):
                    want.update(flags=want['flags'] | 8, throttle=30)   # a failed start is tried again
                if base_name(label) in ('camera-default', 'slim-session'):
                    want['flags'] |= FLAGS['ONLY_ONCE']
                if base_name(label) in ('brightness-sync', 'keepawake', 'first-login', 'spotlight-scope', 'rotated', 'rotated-loginwindow'):
                    want['throttle'] = 0
                self.assertEqual(row, want)
                self.assertEqual(rows[label]['stop'], 0)

        standalone = {Path(f['dest']).stem: plistlib.loads(git_file(SUPERVISOR_KIT, f['source']))
                      for u in self.old_config['unit'] for f in u.get('file', [])
                      if stage.dest_kind(f['dest']) in ('daemon', 'agent') or stage.BUNDLED_AGENT.fullmatch(f['dest'])}
        bluetooth = 'tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist'
        standalone['com.unixnu.piano-bluetooth-path1'] = plistlib.loads(git_file(SUPERVISOR_KIT, bluetooth))
        own = {Path(path).stem for path in OLD_PLISTS.values()} | {'com.unixnu.pianousb-shell'}
        # wifi-join is the last step of airportd-kick.
        # The patched Bluetooth daemon and its start job are retired.
        self.assertEqual(set(standalone) - own - set(rows), {'com.unixnu.piano-wifi-join', 'com.unixnu.piano-bluetooth-path1'})
        seed = {'com.unixnu.piano-boot-settime', 'com.unixnu.piano-boot-install', 'com.unixnu.piano-boot-desk-dev'}
        self.assertEqual(set(rows) - set(supervised) - set(standalone), seed | NEW)
        for label in seed:
            self.assertEqual((rows[label]['legacy'], rows[label]['flags']), (SEED_JOB, 1 | 32))
        for label in sorted(set(standalone) & set(rows)):
            with self.subTest(job=label):
                job, row = standalone[label], rows[label]
                argv = job['ProgramArguments']
                if argv[:2] == ['PianoMonitor', '--run-agent']:
                    argv = argv[2:]
                if argv == ['/usr/local/libexec/piano-osk-setup', '--watch-session']:
                    argv = ['/usr/local/libexec/piano-osk']   # the script did nothing the program does not do
                if job.get('ProcessType') == 'Background':
                    argv = ['/usr/sbin/taskpolicy', '-b', *argv]
                keep = job.get('KeepAlive')
                if label == 'com.unixnu.piano-lw-quiet':
                    keep = {'SuccessfulExit': False}   # switched off with piano-lw-quiet=0 it ends, and stays ended
                flags = (1 if job.get('RunAtLoad') else 0) | (4 if keep is True else 8 if keep == {'SuccessfulExit': False} else 0) | \
                    (64 if job.get('MachServices') else 0)
                if base_name(label) == 'passd-policy':
                    flags |= FLAGS['ONLY_ONCE']
                if base_name(label) in ('osk-watch', 'osk-watch-loginwindow'):
                    self.assertEqual(row['throttle'], 0)
                self.assertEqual((row['argv'], row['flags'] , row['throttle'] or 10, row['stop'] or 15, row['out'], row['err'], row['env']),
                                 (argv, flags, job.get('ThrottleInterval', 10), min(job.get('ExitTimeOut', 15), 15),
                                  job.get('StandardOutPath', ''), job.get('StandardErrorPath', ''),
                                  ' '.join(f'{k}={v}' for k, v in job.get('EnvironmentVariables', {}).items())), label)

    def test_every_task_has_its_program_in_the_kit(self):
        dests = {f['dest'] for u in self.plan['units'] for f in u['files']}
        outside = {'/private/var/settime.sh', '/private/var/piano/desk-dev.sh', '/private/var/piano/userland/install.sh'}   # the seed's own two, the staging
        for row in inventory(self.scheduler):
            payload, argv = row[5], row[11:]
            self.assertTrue((payload or argv[0]) in dests | outside or (payload or argv[0]).startswith(stage.SYSTEM_PROGRAMS), row[1])
            self.assertTrue(argv[0] in dests | outside or argv[0].startswith(stage.SYSTEM_PROGRAMS), row[1])

    def test_the_view_jobs_and_none_in_library(self):
        jobs = {f['dest']: plistlib.loads((ROOT / f['sources'][0]).read_bytes()) for u in self.plan['units'] for f in u['files']
                if f['kind'] != 'file' or stage.view_job(f['dest'])}
        self.assertEqual(set(jobs), {SYSTEM_JOB, SESSION_JOB, SHELL_JOB, SLEEPD_JOB, HEALTHY_JOB})
        self.assertEqual(jobs[SESSION_JOB]['LimitLoadToSessionType'], ['Aqua', 'LoginWindow'])
        self.assertEqual(set(jobs[SYSTEM_JOB]['MachServices']), {'com.unixnu.piano.power-settings'})
        for dest, mode in ((SYSTEM_JOB, 'system'), (SESSION_JOB, 'session')):
            self.assertEqual(jobs[dest]['ProgramArguments'], [HELPER, mode])
            self.assertIs(jobs[dest]['KeepAlive'], True)
        self.assertNotIn(HELPER, str(jobs[SHELL_JOB]))   # the recovery shell does not depend on either helper
        self.assertNotIn(HELPER, str(jobs[SLEEPD_JOB]))
        self.assertNotIn(HELPER, str(jobs[HEALTHY_JOB]))

    def test_the_manifest_the_stager_and_the_installer_name_one_place(self):
        root = tomllib.loads((ROOT / 'configs/userland.toml').read_text())['startup_job_root']
        self.assertEqual(set(stage.VIEW_JOB_DIRS), {root + '/LaunchDaemons', root + '/LaunchAgents'})
        self.assertIn(f'\nVIEW={root}\n', (HERE / 'install.sh').read_text())
        self.assertIn(f'#define VIEW "{root}"\n', (HERE / 'startup-jobs/PianoHelper.c').read_text())

    def test_a_kit_with_a_job_of_ours_in_library_is_refused(self):
        plist = self.tmp / 'com.unixnu.piano-extra.plist'
        plist.write_bytes(plistlib.dumps({'Label': plist.stem, 'ProgramArguments': ['/usr/bin/true'], 'RunAtLoad': True}))
        plan = stage.load_manifest(ROOT / CONFIG)
        plan['units'] = [u for u in plan['units'] if u['name'] == 'piano-helper']
        problems = []
        for directory in ('/Library/LaunchDaemons', '/Library/LaunchAgents', AGENTS):
            unit = {'name': 'extra', 'about': '', 'on': True, 'default_on': True, 'planned': False, 'files': []}
            unit['files'].append(stage.check_file({'source': str(plist), 'dest': f'{directory}/{plist.name}', 'mode': '0644'},
                                                  unit, problems))
            self.assertEqual(problems, [])
            with self.assertRaisesRegex(SystemExit, 'announced by macOS'):
                stage.build_all(dict(plan, units=[*plan['units'], unit]), self.tmp / 'build')

    # ---- PianoHelper ------------------------------------------------------------------------------------------------------

    def test_restart_backoff(self):
        subprocess.run([self.scheduler, 'retry'], check=True, timeout=5)

    def test_path_and_queue_watch(self):
        root = self.tmp / 'watched'
        root.mkdir()
        subprocess.run([self.scheduler, 'paths', root], check=True, timeout=10)

    def test_a_one_shot_is_finished_when_it_ended_by_itself(self):
        root = self.tmp / 'once'
        root.mkdir()
        subprocess.run([self.scheduler, 'once', root], check=True, timeout=20)

    def test_a_helper_killed_in_a_one_shot_runs_it_again(self):
        """What launchd does with a helper that died: SIGKILL to its process group, then a new helper."""
        log, go = self.tmp / 'cut-off/calls', self.tmp / 'cut-off-go'
        install = fixtures.write(self.tmp / 'cut-off-install', f'#!/bin/sh\necho start >> "{log}"\n'
                                 f'while [ ! -e "{go}" ]; do sleep 0.02; done\necho end >> "{log}"\n', 0o755)
        short = fixtures.write(self.tmp / 'cut-off-short', f'#!/bin/sh\necho short >> "{log}"\n', 0o755)
        _, program = self.runtime('cut-off', [('install', 'AT_LOAD | BOOT_ONLY', 10, 0, [install]), ('short', 'AT_LOAD | ONLY_ONCE', 10, 0, [short])])
        state = self.tmp / 'cut-off/state/com.unixnu.test.short'
        with subprocess.Popen([program, 'session'], start_new_session=True) as proc:
            self.await_lines(log, {'start': 1, 'short': 1})
            for _ in range(200):
                if state.exists() and state.stat().st_size:
                    break
                time.sleep(0.02)
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait(timeout=10)
        go.touch()
        for _ in range(2):   # the second helper completes it, the third has nothing left to do
            with subprocess.Popen([program, 'session'], start_new_session=True) as proc:
                self.await_lines(log, {'start': 2, 'end': 1})
                time.sleep(0.4)
                proc.terminate()
                self.assertEqual(proc.wait(timeout=10), 0)
        self.assertCountEqual(log.read_text().split(), ['start', 'short', 'start', 'end'])

    def test_power_settings_relay(self):
        program = self.tmp / 'relay'
        compile_program(JOBS / 'test-relay.c', program, '-fsanitize=address,undefined', '-Wno-unused-function')
        result = subprocess.run([program], capture_output=True, text=True, timeout=20)
        self.assertEqual((result.returncode, result.stdout.strip().splitlines()[-1:]), (0, ['relay: ok']), result.stdout + result.stderr)

    def runtime(self, name, tasks):
        """The real helper with a scratch table and scratch state."""
        root = self.tmp / name
        root.mkdir()
        source = (JOBS / 'PianoHelper.c').read_text()
        for constant, value in (('/Library/Preferences/com.unixnu.piano.startup-disabled', root / 'disabled'), (MIGRATED, root / 'migrated')):
            self.assertEqual(source.count(f'"{constant}"'), 1)
            source = source.replace(f'"{constant}"', json.dumps(str(value)))
        mkdir_state = '    if (mkdir(directory, 0700)'
        source = source.replace(mkdir_state, f'    strlcpy(directory, {json.dumps(str(root / "state"))}, sizeof(directory));\n' + mkdir_state)
        (root / 'PianoHelper.c').write_text(source)
        shutil.copy(JOBS / 'relay.h', root)
        shutil.copy(JOBS / 'PianoSupport.c', root)
        (root / 'tasks.h').write_text('static const struct Task tasks[] = {\n' + ''.join(
            f'    {{ .scope = AQUA, .label = "com.unixnu.test.{label}", .flags = {flags}, .throttle = {throttle}, .stop = {stop},\n'
            f'      .argv = (const char *const[]){{{", ".join(json.dumps(str(a)) for a in argv)}, NULL}} }},\n'
            for label, flags, throttle, stop, argv in tasks) + '};\n')
        compile_program(root / 'PianoHelper.c', root / 'PianoHelper')
        return root, root / 'PianoHelper'

    def await_lines(self, log, wanted, seconds=8):
        expire = time.monotonic() + seconds
        while time.monotonic() < expire:
            lines = log.read_text().splitlines() if log.exists() else []
            if all(lines.count(line) >= count for line, count in wanted.items()):
                return lines
            time.sleep(0.025)
        self.fail(f'expected {wanted}, saw {log.read_text() if log.exists() else ""}')

    def test_refresh_restarts_only_the_changed_task(self):
        log = self.tmp / 'refresh/calls'
        script = lambda text: f'#!/bin/sh\necho {text} >> "{log}"\n'
        programs = self.tmp / 'refresh-programs'
        for name in ('changed', 'same', 'off', 'boot'):
            fixtures.write(programs / name, script(name), 0o755)
        root, program = self.runtime('refresh', [
            ('changed', 'AT_LOAD', 10, 0, [programs / 'changed']), ('same', 'AT_LOAD', 10, 0, [programs / 'same']),
            ('off', 'AT_LOAD', 10, 0, [programs / 'off']), ('boot', 'AT_LOAD | BOOT_ONLY', 10, 0, [programs / 'boot']),
            ('late', 'AT_LOAD', 10, 0, [programs / 'late'])])
        (root / 'disabled').write_text('com.unixnu.test.off\n')
        with subprocess.Popen([program, 'session']) as proc:
            try:
                self.await_lines(log, {'changed': 1, 'same': 1, 'boot': 1})
                for name, text in (('changed', 'updated'), ('boot', 'boot-updated'), ('late', 'late')):
                    fixtures.write(programs / f'{name}.new', script(text), 0o755).replace(programs / name)
                proc.send_signal(signal.SIGUSR1)
                self.await_lines(log, {'updated': 1, 'late': 1})
                time.sleep(0.2)
                self.assertCountEqual(log.read_text().split(), ['changed', 'same', 'boot', 'updated', 'late'])
            finally:
                proc.terminate()
                self.assertEqual(proc.wait(timeout=10), 0)
        # launchd starts the helper again after a crash: what already ran once in this session does not run again.
        with subprocess.Popen([program, 'session']) as proc:
            time.sleep(0.5)
            proc.terminate()
            self.assertEqual(proc.wait(timeout=10), 0)
        self.assertCountEqual(log.read_text().split(), ['changed', 'same', 'boot', 'updated', 'late'])

    def test_a_crash_and_a_hang_leave_the_other_tasks_alone(self):
        log = self.tmp / 'isolation/calls'
        crash = self.tmp / 'crash.c'
        crash.write_text('#include <fcntl.h>\n#include <signal.h>\n#include <unistd.h>\nint main(int argc, char **argv) {\n'
                         ' int fd = open(argv[argc - 1], O_CREAT | O_WRONLY | O_APPEND, 0600);\n'
                         ' if (write(fd, "crash\\n", 6) != 6) return 1;\n raise(SIGSEGV);\n return 0;\n}\n')
        compile_program(crash, self.tmp / 'crash')
        hang = fixtures.write(self.tmp / 'hang', f'#!/bin/sh\ntrap "echo ignored >> \'{log}\'" TERM\necho hang >> "{log}"\n'
                              'while :; do sleep 0.2; done\n', 0o755)
        beat = fixtures.write(self.tmp / 'beat', f'#!/bin/sh\nwhile :; do echo beat >> "{log}"; sleep 0.1; done\n', 0o755)
        root, program = self.runtime('isolation', [
            ('crash', 'AT_LOAD | ON_FAILURE', 1, 0, [self.tmp / 'crash', log]), ('hang', 'AT_LOAD | ALWAYS', 10, 1, [hang]),
            ('missing', 'AT_LOAD | ALWAYS', 1, 0, [self.tmp / 'no-such-program']),
            ('beat', 'AT_LOAD | ALWAYS', 10, 2, [beat])])
        with subprocess.Popen([program, 'session']) as proc:
            try:
                lines = self.await_lines(log, {'crash': 3, 'hang': 1, 'beat': 15})
                self.assertEqual(lines.count('hang'), 1)
                self.assertIsNone(proc.poll())
                started = time.monotonic()
            finally:
                proc.terminate()
                self.assertEqual(proc.wait(timeout=10), 0)
            # The hung task ignored SIGTERM and was killed after its own limit of 1 s.
            self.assertIn('ignored', log.read_text())
            self.assertTrue(0.9 < time.monotonic() - started < 4)

    # ---- the kit ----------------------------------------------------------------------------------------------------------

    def test_live_kit_and_carry(self):
        """The real units through stage.py, with an installed staging of the supervisor kit to carry from."""
        rig = fixtures.Rig(self.tmp / 'carry', '/bin/sh')
        loose = '/Library/LaunchAgents/com.unixnu.piano-rotated.plist'
        bluetooth = '/Library/LaunchDaemons/com.unixnu.piano-bluetooth-path1.plist'
        addon = '/usr/local/libexec/piano-other'
        job = lambda path: fixtures.job_plist(Path(path).stem, ['/usr/bin/true'])
        rig.files([('pad-install', True, [(loose, '0644', job(loose)), (addon, '0755', b'old addon')]),
                   ('piano-bluetooth-path1', True, [(bluetooth, '0644', job(bluetooth)),
                                                    ('/usr/local/libexec/piano-bluetooth-start', '0755', b'#!/bin/sh\n')]),
                   ('piano-system-support', True, [(OLD_PLISTS['system'], '0644', job(OLD_PLISTS['system']))]),
                   ('piano-login-front', True, [('/usr/local/libexec/piano-login-front', '0755', b'#!/bin/sh\n')])])
        plan = stage.load_manifest(ROOT / CONFIG)
        plan['units'] = [u for u in plan['units'] if u['name'] in ('piano-helper', 'pianousb-shell', 'piano-first-login', 'piano-bluetooth-firmware')]
        plan.update(desktop=False, addons=[])
        trust = self.tmp / 'installed.trust'
        trust.write_bytes(fixtures.trust_cache([[b'q' * 20]]))
        out = self.tmp / 'live'
        args = SimpleNamespace(live=out, installed_trust=trust, carry=rig.tmp / 'stage', carry_unit=['pad-install'], drop=[],
                               carry_file=[], no_carry=False, trust_rekey_release=False)
        report = stage.stage_live(args, plan)
        rows, files = stage.read_staging(out / 'staging')
        installed = {r[8]: r for r in rows}
        self.assertFalse([dest for dest in installed if dest.startswith('/Library/Launch')])
        self.assertEqual({SYSTEM_JOB, SESSION_JOB, SHELL_JOB} - set(installed), set())
        self.assertTrue({r[1] for r in rows} <= {'file', 'link'})
        self.assertIn(addon, installed)
        self.assertFalse([dest for dest in installed if 'piano-bluetooth' in dest or 'bluetooth-path1' in dest])
        self.assertIn('/private/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate', installed)
        self.assertEqual(set(report['carry']['dropped']), {'piano-system-support', 'piano-login-front', 'piano-bluetooth-path1'})
        hashes = {f['dest']: f['cdhash'] for f in report['files'] if f['cdhash']}
        self.assertIn(HELPER, hashes)
        self.assertIn(bytes.fromhex(hashes[HELPER]), stage.common.trust_hashes((out / 'kernel.macho.trustcache').read_bytes()))
        subprocess.run(['codesign', '--verify', '--strict', out / 'staging' / installed[HELPER][7]], check=True, timeout=20)

    # ---- the installer ----------------------------------------------------------------------------------------------------

    def monitor_units(self, agents=True):
        """Piano Monitor: with the two sealed agents of the earlier kits, and as it is now, without any."""
        if agents not in self.monitors:
            app = self.tmp / f'app-{agents}/PianoMonitor.app'
            fixtures.write(app / 'Contents/MacOS/PianoMonitor', self.helper.read_bytes(), 0o755)
            fixtures.write(app / 'Contents/Info.plist', plistlib.dumps({
                'CFBundleIdentifier': 'com.unixnu.piano-monitor', 'CFBundleExecutable': 'PianoMonitor',
                'CFBundlePackageType': 'APPL', 'CFBundleVersion': '1'}))
            for name in ('osk-watch', 'passd-policy') if agents else ():
                plist = f'com.unixnu.piano-{name}.plist'
                fixtures.write(app / 'Contents/Library/LaunchAgents' / plist,
                               git_file(SUPERVISOR_KIT, f'tooling/native/piano-monitor-app/LaunchAgents/{plist}'))
            subprocess.run(['codesign', '--sign', '-', '--force', app], check=True, timeout=30, capture_output=True)
            self.monitors[agents] = [(MONITOR + '/' + path.relative_to(app).as_posix(), f'{path.stat().st_mode & 0o777:04o}', path.read_bytes())
                                     for path in sorted(app.rglob('*')) if path.is_file()]
        units = {'piano-monitor-app': [], 'piano-osk': [], 'piano-passd-policy': [('/usr/local/libexec/piano-passd-policy', '0755', b'#!/bin/sh\nexit 0\n')]}
        for file in self.monitors[agents]:
            owner = 'piano-osk' if 'osk-watch' in file[0] else 'piano-passd-policy' if 'passd' in file[0] else 'piano-monitor-app'
            units[owner].append(file)
        return [(name, True, files) for name, files in units.items() if files]

    def old_units(self):
        """The supervisor kit's startup side, from its own commit: the units with a launchd job, their programs as stand-ins."""
        units = self.monitor_units()
        osk = next(files for name, _, files in units if name == 'piano-osk')
        for u in self.old_config['unit']:
            files = [(f['dest'], f['mode'], git_file(SUPERVISOR_KIT, f['source'])) for f in u.get('file', [])
                     if stage.dest_kind(f['dest']) in ('daemon', 'agent') and f['dest'].startswith('/Library/')]
            if files:
                files += [(f['dest'], f['mode'], self.old_helper.read_bytes() if f['dest'] == OLD_HELPER else b'#!/bin/sh\nexit 0\n'
                           if f['mode'] == '0755' else git_file(SUPERVISOR_KIT, f['source']))
                          for f in u['file'] if f['dest'].startswith('/usr/local/')]
                if u['name'] == 'piano-osk':
                    osk.extend(files)
                else:
                    units.append((u['name'], True, files))
        units.append(('piano-login-front', True, [('/usr/local/libexec/piano-login-front', '0755', b'#!/bin/sh\nexit 0\n')]))
        units.append(('piano-first-login', True, [(FIRST_LOGIN, '0755', git_file(SUPERVISOR_KIT, 'tooling/userland/login-items/piano-first-login.sh'))]))
        return units

    def new_units(self, helper=None):
        read = lambda f: (helper or self.helper.read_bytes()) if f['dest'] == HELPER else (ROOT / f['sources'][0]).read_bytes()
        units = [(u['name'], True, [(f['dest'], f['mode'], read(f)) for f in u['files'] if f['dest'] != '/usr/local/libexec/pianousb-shell'])
                 for u in self.plan['units'] if u['name'] in ('piano-helper', 'pianousb-shell', 'piano-first-login')]
        units.append(('piano-osk', True, [('/usr/local/libexec/piano-osk', '0755', b'#!/bin/sh\nexit 0\n')]))
        return [*self.monitor_units(agents=False), *units, ('piano-lw-quiet', True, [('/usr/local/libexec/piano-lw-quiet', '0755', b'#!/bin/sh\nexit 0\n')])]

    def rig(self, name, *, view=True, status='main status=1\n'):
        rig = fixtures.Rig(self.tmp / name, '/bin/sh')
        ctl = (rig.tmp / 'bin/launchctl').read_text()
        self.assertEqual(ctl.count('\n  print)'), 1)
        fixtures.write(rig.tmp / 'bin/launchctl', ctl.replace('\n  print)', SESSION).replace(
            '  kill) grep -qxF "$3" "$L/loaded" ;;', '  kill) grep -qxF "$3" "$L/loaded" ;;'), 0o755)
        point = '/System/Volumes/Preboot/Cryptexes/App/System/Library'
        fixtures.write(rig.tmp / 'bin/mount', f'#!/bin/sh\necho "/dev/disk3s1 on / (apfs)"\n[ {int(view)} = 0 ] || echo "/private/var/ngpu/app-library on {point} (bindfs, local, read-only, union)"\n', 0o755)
        fixtures.write(rig.tmp / 'bin/sleep', '#!/bin/sh\nexit 0\n', 0o755)
        fixtures.write(rig.tmp / 'launchd/status.501', status)
        (rig.tmp / 'launchd/loaded').write_text('gui/501\nuser/501\n')
        source = (HERE / 'install.sh').read_text()
        rig.new = fixtures.write(rig.tmp / 'install-new.sh', source.replace("trap '' HUP", "trap '' HUP\n" + CUTPOINTS), 0o755)
        rig.old = fixtures.write(rig.tmp / 'install-old.sh', git_file(SUPERVISOR_KIT, 'tooling/userland/install.sh'), 0o755)
        return rig

    def install_supervisor_kit(self, rig):
        """The tablet as it is now: the supervisor kit from its own installer, the seed's boot job, and the owner's choices."""
        fixtures.write(rig.root(SEED_JOB), plistlib.dumps({'Label': 'org.droidvm.run.0', 'RunAtLoad': True, 'ProgramArguments':
                                                          ['/bin/sh', '-c', 'sh /private/var/piano/userland/install.sh --boot']}))
        tree = rig.files(self.old_units())
        code, log = rig.run('--live', rig.old)
        self.assertEqual(code, 0, log)
        return tree

    def first_login(self, rig):
        """The queue's worker, as launchd or PianoHelper starts it."""
        run = subprocess.run(['/bin/sh', rig.root(FIRST_LOGIN), '--run'], env=rig.env, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, run.stderr)

    def switch_off(self, rig):
        """As on the tablet: six in the supervisor's list, the two bundled agents not registered in Login Items."""
        fixtures.write(rig.root(MIGRATED), ''.join(f'gui/501 com.unixnu.piano-{name} unregistered\n' for name in OFF
                                                   if name not in ('osk-watch', 'passd-policy')))
        fixtures.write(rig.tmp / 'launchd/status.501', 'main status=1\n')

    @staticmethod
    def library(root):
        return {path.relative_to(root).as_posix() for path in (root / 'Library').glob('Launch*/*')}

    def boot(self, root, uid=501):
        """What the next boot of ROOT runs: {label: set of runners}, and the state each helper task has."""
        states = {}
        status = root.parent / f'launchd/status.{uid}'
        registered = {line.split()[0] for line in status.read_text().splitlines() if line.endswith(' status=1')} if status.exists() else set()
        for line in subprocess.check_output([self.probe, root, str(uid)], text=True, timeout=10).splitlines():
            scope, label, state = line.split()
            states[label] = (scope, state)
        there = lambda path: (root / path.lstrip('/')).is_file()
        old = {row[1]: row[0] for row in inventory(self.old_scheduler)}
        runners = {}
        for label, (scope, state) in states.items():
            runs = runners.setdefault(label, set())
            if there(OLD_PLISTS[scope]) and there(OLD_HELPER) and label in old:
                runs.add('supervisor')
            if there(f'/Library/LaunchDaemons/{label}.plist') or there(f'/Library/LaunchAgents/{label}.plist'):
                runs.add('own job')
            if label.startswith('com.unixnu.piano-boot-') and label.split('-')[-1] in ('settime', 'install', 'dev') and there(SEED_JOB):
                runs.add('seed job')
            if label + '.plist' in registered and there(f'{AGENTS}/{label}.plist'):
                runs.add('app agent')
            if there(SYSTEM_JOB if scope == 'system' else SESSION_JOB) and there(HELPER) and state != 'earlier-definition':
                runs.add('helper')
        shell = there(SHELL_JOB) or there('/Library/LaunchDaemons/com.unixnu.pianousb-shell.plist')
        return runners, {label: state for label, (_, state) in states.items()}, shell

    def check_cut(self, root, old_library):
        runners, states, shell = self.boot(root)
        scopes = {row[1]: row[0] for row in inventory(self.scheduler)}
        self.assertTrue(shell, 'no recovery shell')
        for label, runs in runners.items():
            if label in ('com.unixnu.piano-osk-watch', 'com.unixnu.piano-passd-policy') and not runs and (root / f'{AGENTS}/{label}.plist'.lstrip('/')).exists():
                continue   # the earlier kit's agents, on an account whose owner has them off
            if label == 'com.unixnu.piano-bluetooth-path1' and not runs:
                continue   # this kit does not have it
            job = SYSTEM_JOB if scopes.get(label) == 'system' else SESSION_JOB
            if label in NEW and not runs and not (root / job.lstrip('/')).exists():
                continue   # an earlier layout is in force
            self.assertEqual(len(runs), 1, (label, runs))
        extra = self.library(root) - old_library
        self.assertFalse(extra, 'macOS would announce it')

    def test_upgrade_restores_kit_defaults_and_rollback_restores_choices_at_every_cut(self):
        rig = self.rig('cuts')
        old_stage = self.install_supervisor_kit(rig)
        self.switch_off(rig)
        old_check = rig.run('--check', rig.old)
        self.assertEqual(old_check[0], 1)   # the old kit's own answer on this account before anything of ours: status 3
        self.assertIn('registration status 3', old_check[1])
        old_library = self.library(rig.root('/'))
        self.assertEqual(len(old_library), 9)
        old_choices = rig.root(MIGRATED).read_bytes()
        disabled = lambda: (rig.tmp / 'launchd/disabled').read_text()
        self.assertEqual(disabled(), '')
        old_receipt = rig.root(STATE + '/receipt.tsv').read_bytes()
        new_stage = rig.files(self.new_units())
        (rig.tmp / 'launchd/announced').unlink(missing_ok=True)
        def off_states(root):
            return {label for label, state in self.boot(root)[1].items() if state == 'off'}

        def restore(snapshot):
            for name in ('root', 'launchd'):
                shutil.rmtree(rig.tmp / name)
                subprocess.run(['cp', '-cpPR', snapshot / name, rig.tmp / name], check=True)

        def resume(snapshot, direction, library):
            """The next run after a cut, on a copy of its own."""
            again = copy.copy(rig)
            again.tmp = snapshot / 'again'
            again.tmp.mkdir()
            for name, source in (('root', snapshot), ('launchd', snapshot), ('stage', rig.tmp)):
                subprocess.run(['cp', '-cpPR', source / name, again.tmp / name], check=True)
            again.env = dict(rig.env, LAUNCHD=str(again.tmp / 'launchd'), PIANO_USERLAND_ROOT=str(again.tmp / 'root'))
            code, log = again.run('--live', rig.new)
            self.assertEqual(code, 0, log)
            self.assertEqual(self.library(again.root('/')), library)
            self.check_cut(again.root('/'), old_library)
            self.assertEqual((again.tmp / 'launchd/disabled').read_text(), '')
            if direction == 'rollback':
                self.assertEqual(again.root(MIGRATED).read_bytes(), old_choices)
            else:
                self.assertEqual(set(), off_states(again.root('/')))

        for direction, tree, library in (('upgrade', new_stage, set()), ('rollback', old_stage, old_library)):
            with self.subTest(direction=direction):
                stage.sync_tree(rig.tmp / 'stage', tree)
                if direction == 'rollback':
                    # The tablet has rebooted in between: the new layout runs.
                    (rig.tmp / 'launchd/loaded').write_text('gui/501\nuser/501\nsystem/com.unixnu.piano-system\ngui/501/com.unixnu.piano-session\n'
                                                            'system/com.unixnu.pianousb-shell\n')
                before = (rig.tmp / 'launchd/loaded').read_text()
                cuts = self.tmp / f'{direction}-cuts'
                cuts.mkdir()
                rig.env['CUTS'] = str(cuts)
                code, log = rig.run('--live', rig.new)
                del rig.env['CUTS']
                self.assertEqual(code, 0, log)
                self.assertIn(f'startup layout: {direction} complete, takes effect at the next boot', log)
                # Nothing is started, stopped or switched live, and macOS has nothing to announce.
                self.assertFalse([c for c in rig.calls if c.split()[0] in ('bootstrap', 'bootout', 'enable', 'disable', 'kickstart', 'kill')])
                self.assertEqual((rig.tmp / 'launchd/loaded').read_text(), before)
                self.assertEqual(disabled(), '')
                self.assertFalse((rig.tmp / 'launchd/announced').exists())
                self.assertEqual(self.library(rig.root('/')), library)
                steps = (cuts / 'steps').read_text().splitlines()
                self.assertGreater(len(steps), 15)
                result = self.tmp / f'{direction}-result'
                result.mkdir()
                for name in ('root', 'launchd'):
                    subprocess.run(['cp', '-cpPR', rig.tmp / name, result / name], check=True)
                for index, step in enumerate(steps, 1):
                    with self.subTest(cut=index, step=step.removeprefix(str(rig.root('/')))):
                        self.check_cut(cuts / str(index) / 'root', old_library | {
                            path + '.piano-new' for path in (old_library if direction == 'rollback' else ())})
                        if (cuts / str(index) / 'root' / SESSION_JOB.lstrip('/')).exists() and direction == 'upgrade':
                            self.assertEqual(set(), off_states(cuts / str(index) / 'root'))
                with ThreadPoolExecutor(6) as pool:
                    runs = {pool.submit(resume, cuts / str(index), direction, library): index for index in range(1, len(steps) + 1)}
                    for run, index in runs.items():
                        with self.subTest(resume=index, step=steps[index - 1].removeprefix(str(rig.root('/')))):
                            run.result()
                print(f'startup layout: {len(steps)} cuts of the {direction} checked, each with the boot and the next run after it')
                if direction == 'rollback':
                    # A cut during the rollback leaves the new kit's stage: its next boot goes back to the new layout.
                    middle = next(i for i, step in enumerate(steps, 1) if 'piano-system-support.plist' in step)
                    restore(cuts / str(middle))
                    stage.sync_tree(rig.tmp / 'stage', new_stage)
                    (rig.tmp / 'launchd/loaded').write_text('gui/501\nuser/501\nsystem/com.unixnu.piano-system-support\n')
                    code, log = rig.run('--boot', rig.new)
                    self.assertEqual(code, 0, log)
                    self.assertEqual(self.library(rig.root('/')), set())
                    self.assertEqual(set(), off_states(rig.root('/')))
                    stage.sync_tree(rig.tmp / 'stage', old_stage)
                restore(result)
                if direction == 'upgrade':
                    self.assertEqual({label for label, runs in self.boot(rig.root('/'))[0].items() if runs != {'helper'}}, set())
                    self.assertTrue(rig.root(OLD_HELPER).exists())   # the running layout may still start it
                    code, log = rig.run('--check', rig.new)
                    self.assertEqual(code, 0, log)
                    self.assertIn('takes effect at the next boot', log)
                    # The next boot: the helper is loaded, its boot-install task runs this.
                    (rig.tmp / 'launchd/loaded').write_text('gui/501\nuser/501\nsystem/com.unixnu.piano-system\ngui/501/com.unixnu.piano-session\n'
                                                            'system/com.unixnu.pianousb-shell\n')
                    code, log = rig.run('--boot', rig.new)
                    self.assertEqual(code, 0, log)
                    self.assertFalse(any(rig.root(p).exists() for p in (OLD_HELPER, '/usr/local/libexec/piano-login-front',
                                                                        STATE + '/startup-reboot-pending')))
        # The rollback, then the old kit's next boot and its own check: the same answer as before the upgrade, the tasks still off.
        self.assertEqual(rig.root(MIGRATED).read_bytes(), old_choices)
        self.assertFalse(rig.root(STATE + '/startup-previous').exists())
        (rig.tmp / 'launchd/loaded').write_text('gui/501\nuser/501\n')
        code, log = rig.run('--boot', rig.old)
        self.assertEqual(code, 0, log)
        self.assertFalse(rig.root(HELPER).exists())
        self.assertEqual(sorted(old_receipt.splitlines()), sorted(rig.root(STATE + '/receipt.tsv').read_bytes().splitlines()))
        again = rig.run('--check', rig.old)
        strip = lambda text: [line for line in text.splitlines() if 'loaded in' not in line]
        self.assertEqual((again[0], strip(again[1])), (old_check[0], strip(old_check[1])))
        self.assertFalse((rig.tmp / 'launchd/announced').exists())
        self.assertEqual(list(rig.root(STATE + '/login-items/pending').iterdir()), [])
        self.assertEqual(disabled(), '')

    def test_rollback_leaves_the_old_check_passing(self):
        """The usual account: both agents registered. The old kit's queue registers them again and its check passes."""
        rig = self.rig('registered', status='main status=1\n' + ''.join(f'com.unixnu.piano-{n}.plist status=1\n' for n in ('osk-watch', 'passd-policy')))
        old_stage = self.install_supervisor_kit(rig)
        self.assertEqual(rig.run('--check', rig.old)[0], 0)
        rig.files(self.new_units())
        # At every cut the keyboard watcher runs once: from the app's agent or from the helper, and it is never taken for switched off.
        cuts = rig.tmp / 'cuts'
        cuts.mkdir()
        rig.env['CUTS'] = str(cuts)
        code, log = rig.run('--live', rig.new)
        del rig.env['CUTS']
        steps = (cuts / 'steps').read_text().splitlines()
        watcher = 'com.unixnu.piano-osk-watch'

        def cut(index):
            """The boot after this cut, then the next run of the installer."""
            runs = self.boot(cuts / str(index) / 'root')[0][watcher]
            again = copy.copy(rig)
            again.tmp = cuts / str(index) / 'again'
            again.tmp.mkdir()
            for name, source in (('root', cuts / str(index)), ('launchd', cuts / str(index)), ('stage', rig.tmp)):
                subprocess.run(['cp', '-cpPR', source / name, again.tmp / name], check=True)
            again.env = dict(rig.env, LAUNCHD=str(again.tmp / 'launchd'), PIANO_USERLAND_ROOT=str(again.tmp / 'root'))
            result = again.run('--live', rig.new)
            return runs, result, self.boot(again.root('/'))[1][watcher]

        with ThreadPoolExecutor(6) as pool:
            results = list(pool.map(cut, range(1, len(steps) + 1)))
        for step, (runs, (code_, text), state) in zip(steps, results):
            with self.subTest(step=step.removeprefix(str(rig.root('/')))):
                self.assertEqual((len(runs), code_, state), (1, 0, 'on'), (runs, text))
        self.assertEqual(set().union(*(runs for runs, _, _ in results)), {'app agent', 'helper'})
        self.assertEqual(code, 0, log)
        self.assertEqual(list(rig.root(AGENTS).glob('*')), [])
        self.assertNotIn('osk-watch', rig.root(MIGRATED).read_text() if rig.root(MIGRATED).exists() else '')
        self.assertIn('com.unixnu.piano-osk-watch.plist status=3', (rig.tmp / 'launchd/status.501').read_text())
        stage.sync_tree(rig.tmp / 'stage', old_stage)
        code, log = rig.run('--live', rig.new)
        self.assertEqual(code, 0, log)
        (rig.tmp / 'launchd/loaded').write_text('gui/501\nuser/501\n')
        self.assertEqual(rig.run('--boot', rig.old)[0], 0)
        self.first_login(rig)
        code, log = rig.run('--check', rig.old)
        self.assertEqual(code, 0, log)

    def test_choices_of_the_jobs_beside_the_supervisor(self):
        rig = self.rig('beside')
        old_stage = self.install_supervisor_kit(rig)
        launchd = rig.tmp / 'launchd/disabled'
        launchd.write_text('system/com.unixnu.piano-lw-quiet\nsystem/com.unixnu.piano-wifi-join\n')
        rig.files(self.new_units())
        code, log = rig.run('--live', rig.new)
        self.assertEqual(code, 0, log)
        states = self.boot(rig.root('/'))[1]
        self.assertEqual({label for label, state in states.items() if state == 'off'},
                         {'com.unixnu.piano-lw-quiet', 'com.unixnu.piano-airportd-kick'})
        self.assertEqual(launchd.read_text().split(), ['system/com.unixnu.piano-lw-quiet', 'system/com.unixnu.piano-wifi-join'])
        # Switched off while this layout ran: launchd's switch is the only one the old job has.
        fixtures.write(rig.root('/Library/Preferences/com.unixnu.piano.startup-disabled'), 'com.unixnu.piano-power-settings\n')
        stage.sync_tree(rig.tmp / 'stage', old_stage)
        code, log = rig.run('--live', rig.new)
        self.assertEqual(code, 0, log)
        self.assertIn('system/com.unixnu.piano-power-settings', launchd.read_text().split())
        self.assertFalse(rig.root(MIGRATED).exists())

    def test_upgrade_from_one_job_per_task(self):
        rig = self.rig('view-jobs')
        names = subprocess.check_output(['git', 'ls-tree', '-r', '--name-only', VIEW_KIT, 'tooling/userland/startup-jobs/'],
                                        env=GIT_ENV, cwd=ROOT, text=True).split()
        plists = [(f'{VIEW}/{name.split("/")[-2]}/{name.split("/")[-1]}', '0644', git_file(VIEW_KIT, name)) for name in names if name.endswith('.plist')]
        self.assertEqual(len(plists), 34)
        shell = '/Library/LaunchDaemons/com.unixnu.pianousb-shell.plist'
        plists.append((shell, '0644', git_file(VIEW_KIT, 'tooling/native/pianousb-shell/com.unixnu.pianousb-shell.plist')))
        rig.files([*self.monitor_units(), ('view-jobs', True, plists)])
        code, log = rig.run('--live', rig.new)
        self.assertEqual(code, 0, log)
        fixtures.write(rig.root(SEED_JOB), fixtures.job_plist('org.droidvm.run.0', ['/bin/sh', '-c', 'true']))
        # That kit's own records: a list of the supervisor's time, and the owner's switches in launchd (camera-default is on again).
        fixtures.write(rig.root(MIGRATED), 'gui/501 com.unixnu.piano-camera-default unregistered\ngui/501 com.unixnu.piano-rotated unregistered\n')
        suffix = {'osk-watch': '-aqua', 'passd-policy': '-aqua'}
        switched = [f'user/501/com.unixnu.piano-{name}{suffix.get(name, "")}' for name in OFF if name != 'camera-default']
        (rig.tmp / 'launchd/disabled').write_text('\n'.join(switched) + '\n')
        fixtures.write(rig.root(STATE + '/startup-choices.tsv'), 'x\n')
        # Two of that installer's names are folders (pad2, 2026-12-26: `rm -f` failed on them in the last step).
        for name in ('startup-choices.before', 'startup-choices.after', 'startup-retired', 'startup-handover'):
            fixtures.write(rig.root(f'{STATE}/{name}/kept'), name)
        rig.files(self.new_units())
        code, log = rig.run('--live', rig.new)
        self.assertEqual(code, 0, log)
        self.assertEqual({path.name for path in rig.root(VIEW).glob('Launch*/*')}, {Path(p).name for p in (SYSTEM_JOB, SESSION_JOB, SHELL_JOB)})
        self.assertEqual(self.library(rig.root('/')), set())
        self.assertEqual([path.name for path in rig.root(STATE).glob('startup-*') if path.name not in ('startup-previous', 'startup-reboot-pending')], [])
        aside, = rig.root(STATE).glob('aside-*')   # nothing is deleted: one dated folder of this run, named in the log
        self.assertEqual({path.name for path in aside.iterdir()},
                         {'startup-choices.tsv', 'startup-choices.before', 'startup-choices.after', 'startup-retired', 'startup-handover'})
        self.assertEqual((aside / 'startup-choices.before/kept').read_text(), 'startup-choices.before')
        self.assertIn(f'{STATE}/startup-choices.before: stale, moved aside to {STATE}/{aside.name}/startup-choices.before', log)
        states = self.boot(rig.root('/'))[1]
        self.assertEqual({label for label, state in states.items() if state == 'off'},
                         {f'com.unixnu.piano-{name}' for name in ('osk-watch', 'passd-policy', 'rotated', 'slim-session')})
        self.assertEqual((rig.tmp / 'launchd/disabled').read_text().split(), switched)

    # ---- the passd policy at login ----------------------------------------------------------------------------------------

    PASSD, TARGET = '/usr/local/libexec/piano-passd-policy', 'gui/501/com.apple.passd'
    IN_FORCE = 'PASS disabled=true loaded=false uid=501 policy=passd1\n'

    def passd_rig(self, name, *, in_force=True):
        """The kit with the real policy, installed and registered in an earlier session; then a boot with nobody logged in."""
        rig = self.rig(name)
        ctl = rig.tmp / 'bin/launchctl'
        # A passd that does not go away: $LAUNCHD/stuck.
        fixtures.write(ctl, ctl.read_text().replace('case "$1" in\n', '[ "$1" != bootout ] || [ ! -e "$L/stuck" ] || exit 5\ncase "$1" in\n', 1), 0o755)
        fixtures.write(rig.tmp / 'bin/id', '#!/bin/sh\necho "$TEST_UID"\n', 0o755)
        fixtures.write(rig.tmp / 'bin/ioreg', '#!/bin/sh\ncat "$LAUNCHD/keystore" 2>/dev/null || :\n', 0o755)   # no AppleKeyStore until the file is there
        rig.env['TEST_UID'] = '0'
        rig.files([(unit, on, [(dest, mode, (HERE / 'piano-passd-policy.sh').read_bytes() if dest == self.PASSD else data)
                               for dest, mode, data in files]) for unit, on, files in self.new_units()])
        self.session(rig, 501)
        code, log = rig.run('--live', rig.new)
        self.assertEqual(code, 0, log)
        self.assertEqual(self.passd_status(rig), self.IN_FORCE)
        self.assertEqual(self.pending(rig), [])
        if not in_force:
            for path in ('applied', 'original'):
                rig.root(f'{STATE}/passd-policy/{path}').unlink()
            (rig.tmp / 'launchd/disabled').write_text('')
        self.boot_installer(rig)
        return rig

    def boot_installer(self, rig):
        self.session(rig)
        code, log = rig.run('--boot', rig.new)
        self.assertEqual(code, 0, log)
        self.assertIn('PENDING gui/501 absent', self.passd_status(rig))

    def session(self, rig, *uids):
        """The launchd jobs of this layout, and the desktop sessions of UIDS."""
        (rig.tmp / 'launchd/loaded').write_text('system/com.unixnu.piano-system\nsystem/com.unixnu.pianousb-shell\n' + ''.join(
            f'gui/{uid}\nuser/{uid}\ngui/{uid}/com.unixnu.piano-session\n' for uid in uids))

    def passd_status(self, rig):
        return rig.root(STATE + '/passd-policy/status').read_text()

    def pending(self, rig):
        return [path.name for path in rig.root(STATE + '/login-items/pending').iterdir()]

    def log_in(self, rig, *uids, passd=False):
        """The last of UIDS logs in: the queue's worker if a request waits, and each desktop task the helper starts in that session."""
        self.session(rig, *uids)
        if passd:
            with (rig.tmp / 'launchd/loaded').open('a') as loaded:
                loaded.write(self.TARGET + '\n')
        (rig.tmp / 'launchd/calls').write_text('')
        if self.pending(rig):
            self.first_login(rig)
        states = self.boot(rig.root('/'), uids[-1])[1]
        for row in inventory(self.scheduler):
            if row[0] == 'aqua' and states[row[1]] == 'on' and row[11].startswith('/usr/local/'):
                subprocess.run(['/bin/sh', rig.root(row[11]), *row[12:]], env={**rig.env, 'TEST_UID': str(uids[-1])},
                               capture_output=True, text=True, timeout=30)
        return (rig.tmp / 'launchd/calls').read_text().splitlines()

    def test_login_records_a_passd_policy_in_force_without_a_queued_request(self):
        """Tablet 1, 2026-12-26: the boot installer wrote PENDING, nothing was queued, and --check failed from the login on."""
        rig = self.passd_rig('passd-in-force')
        self.assertEqual(self.pending(rig), [])
        self.assertEqual(rig.run('--check', rig.new)[0], 0)   # nobody is logged in
        self.log_in(rig, 502)
        self.assertIn('PENDING gui/501 absent', self.passd_status(rig))   # another account says nothing about uid 501
        calls = self.log_in(rig, 501)
        self.assertEqual(self.passd_status(rig), self.IN_FORCE)
        self.assertFalse([c for c in calls if c.split()[0] in ('disable', 'enable', 'bootout', 'bootstrap')], calls)   # read, not applied again
        code, log = rig.run('--check', rig.new)
        self.assertEqual(code, 0, log)
        self.log_in(rig, 501, 502)
        self.assertEqual(self.passd_status(rig), self.IN_FORCE)
        code, log = rig.run('--check', rig.new)
        self.assertEqual(code, 0, log)
        # The recorded PASS does not blind the check: passd is loaded after all.
        with (rig.tmp / 'launchd/loaded').open('a') as loaded:
            loaded.write(self.TARGET + '\n')
        code, log = rig.run('--check', rig.new)
        self.assertEqual(code, 1, log)
        self.assertIn('FAIL passd remains loaded', log)

    def test_login_never_records_a_passd_policy_that_is_not_in_force(self):
        rig = self.passd_rig('passd-stuck')
        (rig.tmp / 'launchd/stuck').touch()
        self.log_in(rig, 501, passd=True)   # disabled, but loaded, and it does not go
        self.assertEqual(self.passd_status(rig), 'FAIL passd still loaded after bootout\n')
        code, log = rig.run('--check', rig.new)
        self.assertEqual(code, 1, log)
        self.assertIn('FAIL passd remains loaded', log)
        # Never applied to this account: the login applies it, as the queue's step did, and only then records it.
        rig = self.passd_rig('passd-first', in_force=False)
        self.assertEqual([c for c in self.log_in(rig, 501, passd=True) if c.split()[0] in ('disable', 'bootout')],
                         [f'disable {self.TARGET}', f'bootout {self.TARGET}'])
        self.assertEqual(self.passd_status(rig), self.IN_FORCE)
        self.assertEqual(rig.run('--check', rig.new)[0], 0)

    def test_login_keeps_the_owners_passd(self):
        rig = self.passd_rig('passd-owner')
        (rig.tmp / 'launchd/disabled').write_text('')
        (rig.tmp / 'launchd/enabled').write_text('user/501/com.apple.passd\n')
        calls = self.log_in(rig, 501, passd=True)
        self.assertEqual(self.passd_status(rig), 'PASS disabled=false loaded=true uid=501 policy=owner\n')
        self.assertFalse([c for c in calls if c.split()[0] in ('disable', 'bootout')], calls)
        code, log = rig.run('--check', rig.new)
        self.assertEqual(code, 0, log)
        self.assertIn('policy=owner', log)

    def test_login_gives_passd_back_once_its_dependencies_are_there(self):
        rig = self.passd_rig('passd-stock')
        (rig.tmp / 'launchd/keystore').write_text('+-o AppleKeyStore  <class AppleKeyStore, id 0x100000400, registered, matched, active>\n')
        self.log_in(rig, 501)
        self.assertEqual(self.passd_status(rig), self.IN_FORCE)   # nfcd is still switched off
        for expected in ([f'enable {self.TARGET}', 'bootstrap gui/501'], []):
            session = self.session
            self.session = lambda rig, *uids: (session(rig, *uids), self.also_loaded(rig, 'system/com.apple.nfcd', *[] if expected else [self.TARGET]))
            calls = self.log_in(rig, 501)
            del self.session
            self.assertEqual([' '.join(c.split()[:2]) for c in calls if c.split()[0] in ('disable', 'enable', 'bootout', 'bootstrap')], expected)
            self.assertEqual(self.passd_status(rig), 'PASS disabled=false loaded=true uid=501 policy=stock\n')
        self.assertEqual(rig.run('--check', rig.new)[0], 0)

    def also_loaded(self, rig, *labels):
        with (rig.tmp / 'launchd/loaded').open('a') as loaded:
            loaded.write(''.join(f'{label}\n' for label in labels))

    def test_login_with_a_queued_request_records_the_passd_policy(self):
        rig = self.passd_rig('passd-queued')
        rig.root(STATE + '/login-items/done/501').unlink()   # an account that was never registered
        self.boot_installer(rig)
        self.assertEqual(self.pending(rig), ['501'])
        self.log_in(rig, 501)
        self.assertEqual((self.pending(rig), rig.root(STATE + '/login-items/done/501').read_text()), ([], 'main\n'))
        self.assertEqual(self.passd_status(rig), self.IN_FORCE)
        code, log = rig.run('--check', rig.new)
        self.assertEqual(code, 0, log)

    def test_a_passd_task_that_is_switched_off_does_not_run_at_login(self):
        label = 'com.unixnu.piano-passd-policy'
        for file, text in (('/Library/Preferences/com.unixnu.piano.startup-disabled', f'{label}\n'), (MIGRATED, f'gui/501 {label} disabled\n')):
            with self.subTest(file=file):
                rig = self.passd_rig('passd-off-' + Path(file).suffix[1:])
                fixtures.write(rig.root(file), text)
                self.log_in(rig, 501)
                self.assertIn('PENDING gui/501 absent', self.passd_status(rig))
                self.assertEqual(rig.run('--check', rig.new)[0], 1)   # as before: nothing recorded the policy at this login

    def test_no_view_in_this_boot_changes_nothing(self):
        rig = self.rig('no-view', view=False)
        self.install_supervisor_kit(rig)
        library, receipt = self.library(rig.root('/')), rig.root(STATE + '/receipt.tsv').read_bytes()
        rig.files(self.new_units())
        code, log = rig.run('--check-retirements', rig.new)   # what apply-update.sh asks before it publishes the stage
        self.assertEqual(code, 1, log)
        self.assertIn('no App-cryptex view', log)
        self.assertEqual(rig.root(STATE + '/receipt.tsv').read_bytes(), receipt)
        code, log = rig.run('--boot', rig.new)
        self.assertEqual(code, 1, log)
        self.assertEqual(self.library(rig.root('/')), library)
        self.assertTrue(rig.root(OLD_HELPER).exists())
        self.check_cut(rig.root('/'), library)

    def test_fresh_seed_and_later_updates(self):
        rig = self.rig('fresh')
        fixtures.write(rig.root(SEED_JOB), fixtures.job_plist('org.droidvm.run.0', ['/bin/sh', '-c', 'true']))
        loaded = ['gui/501', 'user/501', 'system/com.unixnu.piano-system', 'system/com.unixnu.pianousb-shell', 'gui/501/com.unixnu.piano-session']
        (rig.tmp / 'launchd/loaded').write_text('\n'.join(loaded) + '\n')
        ctl = rig.tmp / 'bin/launchctl'
        ctl.write_text(ctl.read_text().replace('''  print) grep -qxF "$2" "$L/loaded" || exit 113''',
                                               '''  print) grep -qxF "$2" "$L/loaded" || exit 113\n    printf '\\tpid = 77\\n\''''))
        rig.files(self.new_units())
        code, log = rig.run('--boot', rig.new)
        self.assertEqual(code, 0, log)
        self.assertEqual(self.library(rig.root('/')), set())
        self.assertFalse(rig.root(STATE + '/startup-reboot-pending').exists())
        signals = [c for c in rig.calls if c.startswith('kill ')]
        self.assertEqual(signals, ['kill SIGUSR1 system/com.unixnu.piano-system', 'kill SIGUSR1 gui/501/com.unixnu.piano-session'])
        self.assertEqual({label for label, state in self.boot(rig.root('/'))[1].items() if state == 'off'}, set())
        self.first_login(rig)
        code, log = rig.run('--check', rig.new)
        self.assertEqual(code, 0, log)
        self.assertIn('com.unixnu.piano-system: loaded in system from /System/Cryptexes/App/System/Library/LaunchDaemons/com.unixnu.piano-system.plist', log)
        # Nothing changed: nobody is signalled.
        code, log = rig.run('--live', rig.new)
        self.assertEqual((code, [c for c in rig.calls if c.split()[0] in ('kill', 'bootstrap', 'bootout')]), (0, []), log)
        # A plist of ours in /Library, and a helper that is not loaded, fail the check.
        stray = fixtures.write(rig.root('/Library/LaunchAgents/com.unixnu.piano-extra.plist'), fixtures.job_plist('com.unixnu.piano-extra', ['/usr/bin/true']))
        self.assertIn('a startup job is still in place', rig.run('--check', rig.new)[1])
        self.assertEqual(rig.run('--check', rig.new)[0], 1)
        stray.unlink()
        # A record in Login Items is information, not a fault.
        checker = fixtures.write(rig.tmp / 'btm.sh', '\n'.join(['R=', 'say() { echo "$*"; }', *(HERE / 'install.sh').read_text()[
            (HERE / 'install.sh').read_text().index('startup_btm() {'):].split('\n}\n')[0].splitlines(), '}',
            *[line for line in (HERE / 'install.sh').read_text().splitlines() if line.lstrip().startswith('startup_btm | while')]]) + '\n')
        fixtures.write(rig.tmp / 'bin/sfltool', """#!/bin/sh
printf ' Records for UID 0 : X\\n #1:\\n  Type: legacy daemon (0x10010)\\n  Disposition: [enabled, allowed, notified] (0xb)\\n  Identifier: 16.org.droidvm.run.0\\n  URL: file:///x\\n'
""", 0o755)
        self.assertEqual(subprocess.run(['/bin/sh', checker], env=rig.env, capture_output=True, text=True, timeout=10).stdout,
                         'Login Items: record of uid 0: org.droidvm.run.0 (daemon, enabled)\n')
        (rig.tmp / 'launchd/loaded').write_text('\n'.join(loaded[:2] + loaded[3:]) + '\n')
        code, log = rig.run('--check', rig.new)
        self.assertEqual(code, 1, log)
        self.assertIn('com.unixnu.piano-system: not loaded in system', log)


if __name__ == '__main__':
    unittest.main()
