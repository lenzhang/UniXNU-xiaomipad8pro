#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Startup jobs as launchd system jobs in the App-cryptex view (docs/startup-jobs.md).

Checks the inventory against the installed Step 3.6.92k kit (its supervisor's own task table, compiled from the 92k source), the
regression guard (no Piano job under /Library but the USB recovery shell's), the trust of every program, and the installer's
hand-over: upgrade from and rollback to the 92k file list, with a boot model at every cut of both directions."""
from collections import Counter
import importlib.util
import os
from pathlib import Path
import plistlib
import shutil
import signal
import subprocess
import tempfile
import tomllib
import unittest

import stage

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PREDECESSOR = 'e1176c0aa'   # the installed userland kit, Step 3.6.92k
CONFIG = 'configs/userland.toml'
VIEW_DAEMONS = '/private/var/ngpu/app-library/LaunchDaemons'
VIEW_AGENTS = '/private/var/ngpu/app-library/LaunchAgents'
VIEW_DIRS = (VIEW_DAEMONS, VIEW_AGENTS)
LIBRARY_DIRS = ('/Library/LaunchDaemons', '/Library/LaunchAgents')
USB_SHELL = '/Library/LaunchDaemons/com.unixnu.pianousb-shell.plist'
BINARY = '/usr/local/libexec/PianoSupport'
CATALOG = '/usr/local/libexec/piano-startup-retired.tsv'
STATE = '/private/var/db/piano-userland'
SUPERVISOR_PLISTS = {'system': '/Library/LaunchDaemons/com.unixnu.piano-system-support.plist',
                     'aqua': '/Library/LaunchAgents/com.unixnu.piano-session-support.plist',
                     'loginwindow': '/Library/LaunchAgents/com.unixnu.piano-loginwindow-support.plist'}
SUPERVISORS = {Path(p).stem for p in SUPERVISOR_PLISTS.values()}
# 92k's own launchd jobs beside the supervisor (docs/startup-jobs.md, Step 87 exceptions), with their view labels. The two
# Piano Monitor agents get new labels: unregistering the bundled agent boots out its label, which must not stop the view job.
EXCEPTIONS = {'com.unixnu.piano-lw-quiet': 'com.unixnu.piano-lw-quiet',
              'com.unixnu.piano-power-settings': 'com.unixnu.piano-power-settings',
              'com.unixnu.piano-wifi-join': 'com.unixnu.piano-wifi-join',
              'com.unixnu.piano-osk-watch-loginwindow': 'com.unixnu.piano-osk-watch-loginwindow',
              'com.unixnu.piano-osk-watch': 'com.unixnu.piano-osk-watch-aqua',
              'com.unixnu.piano-passd-policy': 'com.unixnu.piano-passd-policy-aqua'}
BLUETOOTH = 'com.unixnu.piano-bluetooth-path1'
AQUA = {'com.unixnu.piano-osk-watch': 'com.unixnu.piano-osk-watch-aqua',
        'com.unixnu.piano-passd-policy': 'com.unixnu.piano-passd-policy-aqua'}
AQUA_HELPER = '/usr/local/libexec/piano-startup-aqua-handover'
LOGIN_STATE = STATE + '/login-items'
NETWORK = {'com.unixnu.piano-wifi-join', 'com.unixnu.piano-wifi-supplicant', 'com.unixnu.piano-wifi-controls',
           'com.unixnu.piano-airportd-kick', 'com.unixnu.piano-usbnet-address'}
SCOPES = {None: 'system', 'Aqua': 'aqua', 'LoginWindow': 'loginwindow'}
JOB_KEYS = {'Label', 'ProgramArguments', 'RunAtLoad', 'LaunchOnlyOnce', 'KeepAlive', 'ThrottleInterval', 'StartInterval',
            'WatchPaths', 'QueueDirectories', 'EnvironmentVariables', 'StandardOutPath', 'StandardErrorPath',
            'LimitLoadToSessionType', 'MachServices', 'ExitTimeOut', 'ProcessType'}

# A cut after each rename, publication, receipt write and durable barrier. Commands in a command substitution inherit the
# installer's PID and share the same cut sequence.
CUTPOINTS = r'''
installer_pid=$$
checkpoint() {
  [ -n "${CUTS:-}" ] || return 0
  printf '%s\n' "$*" >> "$CUTS/steps" || exit 99
  n=$(wc -l < "$CUTS/steps" | tr -d ' ')
  snapshot=$CUTS/$n
  /bin/mkdir "$snapshot" && /bin/cp -pPR "$PIANO_USERLAND_ROOT" "$snapshot/root" &&
    /bin/cp -pPR "$LAUNCHD" "$snapshot/launchd" || exit 99
  if [ "${CUT_AT:-}" = "$n" ]; then kill -KILL "$installer_pid"; fi
}
cut_path() {
  local last
  for last; do :; done
  case "$last" in
    "$R"/Library/Launch*/*.plist|"$R"/private/var/ngpu/app-library/Launch*/*.plist|"$R/usr/local/libexec/PianoSupport"|\
    "$R/usr/local/libexec/piano-startup-retired.tsv"|"$R/usr/local/libexec/piano-first-login"|\
    "$R/usr/local/libexec/piano-startup-aqua-handover"|"$R/usr/local/libexec/piano-passd-policy"|\
    "$R/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor"|\
    "$R/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/"*.plist|\
    "$STATE"/login-items/pending/*|"$STATE"/login-items/done/*|"$STATE"/startup-retired/*|"$STATE"/startup-handover|\
    "$STATE"/startup-reboot-pending|"$STATE/receipt.tsv"|"$STATE/pending.tsv")
      checkpoint "$last" ;;
  esac
}
mv() { command mv "$@" && cut_path "$@"; }
rm() { command rm "$@" && cut_path "$@"; }
'''

spec = importlib.util.spec_from_file_location('stage_fixtures', HERE / 'test-stage.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)


def git(*args):
    return subprocess.check_output(['git', *args], cwd=ROOT, timeout=30)


def base_file(path):
    return git('show', f'{PREDECESSOR}:{path}')


def unchanged(paths):
    """True when PATHS (git pathspecs) are the same in the worktree as in the installed kit."""
    return subprocess.run(['git', 'diff', '--quiet', PREDECESSOR, '--', *paths], cwd=ROOT, timeout=30).returncode == 0


def compile_program(src, dest):
    subprocess.run(['xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2', str(src), '-o', str(dest)],
                   check=True, timeout=120)


def flags_of(job):
    """The 92k supervisor's trigger bits (startup-jobs/PianoSupport.c) for the launchd keys of JOB."""
    flags = (1 if job.get('RunAtLoad') else 0) | (2 if job.get('LaunchOnlyOnce') else 0)
    if job.get('KeepAlive') is True:
        flags |= 4
    if job.get('KeepAlive') == {'SuccessfulExit': False}:
        flags |= 8
    path = ''
    if job.get('WatchPaths'):
        flags |= 16
        path, = job['WatchPaths']
    if job.get('QueueDirectories'):
        flags |= 32
        path, = job['QueueDirectories']
    return flags, path


class StartupJobs(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix='piano-startup-tests-')
        cls.addClassCleanup(temp.cleanup)
        cls.tmp = Path(temp.name).resolve()
        # The installed kit's supervisor, built from its own source: its task table and its yield rule (legacy_owns).
        old = cls.tmp / '92k'
        old.mkdir()
        for name in ('PianoSupport.c', 'tasks.h', 'test-scheduler.c'):
            (old / name).write_bytes(base_file(f'tooling/userland/startup-jobs/{name}'))
        cls.scheduler = cls.tmp / 'scheduler'
        compile_program(old / 'test-scheduler.c', cls.scheduler)
        cls.binary = cls.tmp / 'PianoSupport'
        compile_program(old / 'PianoSupport.c', cls.binary)
        probe = cls.tmp / 'boot-probe.c'
        probe.write_text('''
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
static const char *root;
static uid_t uid;
static int rooted_stat(const char *path, struct stat *info) {
    char full[4096];
    snprintf(full, sizeof(full), "%s%s", root, path);
    return lstat(full, info);
}
static FILE *rooted_open(const char *path, const char *mode) {
    char full[4096];
    snprintf(full, sizeof(full), "%s%s", root, path);
    return fopen(full, mode);
}
static uid_t test_uid(void) { return uid; }
#define lstat rooted_stat
#define fopen rooted_open
#define getuid test_uid
#define main support_main
''' + f'#include "{old / "PianoSupport.c"}"\n' + '''
#undef main
int main(int argc, char **argv) {
    if (argc != 3) return 1;
    root = argv[1];
    uid = (uid_t)strtoul(argv[2], NULL, 10);
    for (int scope = SYSTEM; scope <= LOGINWINDOW; scope++) {
        bool disabled[COUNT(tasks)] = {false};
        if (read_migrated(scope, disabled)) return 1;
        for (size_t i = 0; i < COUNT(tasks); i++) {
            if ((int)tasks[i].scope == scope)
                printf("%s %d %d\\n", tasks[i].label, legacy_owns(&tasks[i]), disabled[i]);
        }
    }
    return 0;
}
''')
        cls.boot_probe = cls.tmp / 'boot-probe'
        compile_program(probe, cls.boot_probe)
        cls.base = tomllib.loads(base_file(CONFIG).decode())
        cls.usb_shell = base_file('tooling/native/pianousb-shell/com.unixnu.pianousb-shell.plist')
        root = cls.base['startup_job_root']   # the installed kit's @startup/ (stage.py)
        for unit in cls.base['unit']:
            for f in unit.get('file', []):
                if f['dest'].startswith('@startup/'):
                    f['dest'] = root + f['dest'][len('@startup'):]
        cls.plan = stage.load_manifest(ROOT / CONFIG)
        cls.tasks = cls.inventory()

    @classmethod
    def inventory(cls):
        output = subprocess.check_output([cls.scheduler, 'inventory'], text=True, timeout=5)
        rows = {}
        for line in output.splitlines():
            scope, label, flags, throttle, interval, path, env, out, err, *argv = line.split('\t')
            assert label not in rows, label
            rows[label] = (scope, int(flags), int(throttle), int(interval), path, env, out, err, argv)
        return rows

    def scripts(self):
        """Staged scripts: dest -> first line."""
        return {f['dest']: (ROOT / f['sources'][0]).read_bytes().split(b'\n', 1)[0].decode()
                for unit in self.plan['units'] for f in unit['files'] if f['build'] == 'copy' and f['mode'] == '0755'}

    def direct(self, argv):
        """ARGV as the 92k supervisor ran it: it executed a script itself (the kernel read its #! line); a view job names the
        interpreter, an Apple program, so launchd's program is never our file."""
        if len(argv) > 3 and argv[:2] == ['/bin/sh', AQUA_HELPER]:
            return self.direct(argv[3:])
        line = self.scripts().get(argv[1]) if len(argv) > 1 else None
        if argv[0] in ('/bin/sh', '/bin/bash') and line == '#!' + argv[0]:
            return argv[1:]
        return argv

    def view_jobs(self):
        jobs = {}
        for unit in self.plan['units']:
            for f in unit['files']:
                if stage.view_job(f['dest']):
                    job = plistlib.loads((ROOT / f['sources'][0]).read_bytes())
                    self.assertNotIn(job['Label'], jobs)
                    self.assertEqual(Path(f['dest']).stem, job['Label'])
                    self.assertEqual((f['mode'], f['owner'], f['build']), ('0644', 'root:wheel', 'copy'))
                    jobs[job['Label']] = (unit['name'], f['dest'], job)
        return jobs

    def base_jobs(self):
        """The installed kit's own launchd definitions (outside the supervisor): label -> (unit, dest, plist)."""
        jobs = {}
        for unit in self.base['unit']:
            for f in unit.get('file', []):
                if f['dest'].endswith('.plist') and ('/LaunchDaemons/' in f['dest'] or '/LaunchAgents/' in f['dest']):
                    job = plistlib.loads(base_file(f['source']))
                    jobs[job['Label']] = (unit['name'], f['dest'], job)
        return jobs

    # ---- inventory ------------------------------------------------------------------------------------------------------------

    def test_every_92k_task_and_exception_is_one_view_job_with_the_same_triggers(self):
        jobs = self.view_jobs()
        self.assertEqual(set(jobs), set(self.tasks) | set(EXCEPTIONS.values()))
        self.assertEqual(len(jobs), 34)
        for label, (unit, dest, job) in jobs.items():
            with self.subTest(job=label):
                self.assertLessEqual(set(job), JOB_KEYS)
                scope = SCOPES[job.get('LimitLoadToSessionType')]
                self.assertEqual(dest.startswith(VIEW_DAEMONS + '/'), scope == 'system')
                self.assertNotIn('Disabled', job)
        for label, row in self.tasks.items():
            with self.subTest(task=label):
                job = jobs[label][2]
                flags, path = flags_of(job)
                env = ' '.join(f'{k}={v}' for k, v in job.get('EnvironmentVariables', {}).items())
                expected = self.tasks[label]
                if label in ('com.unixnu.piano-airportd-kick', 'com.unixnu.piano-usbnet-address'):
                    # Early discovery now retries a transient timeout; the old supervisor's one-shot policy is the only
                    # intentional trigger difference (bounded by launchd, never a shell busy loop).
                    scope, old_flags, _throttle, interval, *rest = expected
                    expected = (scope, old_flags | 8, 30, interval, *rest)
                self.assertEqual((SCOPES[job.get('LimitLoadToSessionType')], flags, job.get('ThrottleInterval', 0),
                                  job.get('StartInterval', 0), path, env, job.get('StandardOutPath', ''),
                                  job.get('StandardErrorPath', ''), self.direct(job['ProgramArguments'])), expected)
        old = self.base_jobs()
        for old_label, label in EXCEPTIONS.items():
            with self.subTest(exception=old_label):
                before = dict(old[old_label][2])
                after = dict(jobs[label][2])
                # A bundled agent ran through Piano Monitor's helper and named its bundle; the view job names its program.
                for key in ('BundleProgram', 'AssociatedBundleIdentifiers'):
                    before.pop(key, None)
                if old[old_label][1].startswith('/Applications/'):
                    before.setdefault('LimitLoadToSessionType', 'Aqua')
                    self.assertEqual(before['ProgramArguments'][:2], ['PianoMonitor', '--run-agent'])
                    before['ProgramArguments'] = before['ProgramArguments'][2:]
                before['Label'] = label
                after['ProgramArguments'] = self.direct(after['ProgramArguments'])
                before['ProgramArguments'] = self.direct(before['ProgramArguments'])
                self.assertEqual(after, before)
        listed = [line.split('\t')[1] for line in base_file(
            'tooling/userland/startup-jobs/retired.tsv').decode().splitlines() if line and not line.startswith('#')]
        self.assertLessEqual(set(self.tasks), set(listed))
        bt = plistlib.loads(base_file('tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist'))
        self.assertEqual(bt['Label'], BLUETOOTH)
        self.assertEqual(stage.BT_VIEW_JOB, f'{VIEW_DAEMONS}/{BLUETOOTH}.plist')

    def test_no_piano_job_under_library_but_the_usb_shell(self):
        # The regression guard: anything Piano under /Library/LaunchDaemons or /Library/LaunchAgents is a Login Items row.
        library = sorted(f['dest'] for unit in self.plan['units'] for f in unit['files']
                         if f['dest'].startswith(tuple(d + '/' for d in LIBRARY_DIRS)) and 'piano' in f['dest'].lower())
        self.assertEqual(library, [USB_SHELL])
        shell = next(f for unit in self.plan['units'] for f in unit['files'] if f['dest'] == USB_SHELL)
        old = next(f for unit in self.base['unit'] for f in unit.get('file', []) if f['dest'] == USB_SHELL)
        self.assertEqual((ROOT / shell['sources'][0]).read_bytes(), base_file(old['source']))
        self.assertEqual((shell['mode'], shell['owner']), (old.get('mode', '0644'), 'root:wheel'))
        self.assertFalse(any(u['name'] in SUPERVISORS | {'piano-system-support', 'piano-session-support',
                                                        'piano-loginwindow-support'} for u in self.plan['units']))
        self.assertFalse(any(f['dest'] in (BINARY, CATALOG) for u in self.plan['units'] for f in u['files']))
        self.assertTrue(stage.BT_VIEW_JOB.startswith(VIEW_DAEMONS + '/'))
        # Piano Monitor (its own Login Items app entry) is byte-identical: same seal, same CDHash in the installed trust cache.
        monitor = [f for unit in self.plan['units'] if unit['name'] == 'piano-monitor-app' for f in unit['files']]
        self.assertTrue(monitor)
        self.assertTrue(unchanged(sorted({f':(glob){p}' for f in monitor for p in (*f['sources'], *f['inputs'], *f['command'])})))
        app = next(u for u in self.base['unit'] if u['name'] == 'piano-monitor-app')
        self.assertEqual(sorted(f['dest'] for f in monitor), sorted(f['dest'] for f in app['file']))

    def test_every_program_is_already_trusted(self):
        files = {f['dest']: f for unit in self.plan['units'] for f in unit['files']}
        old = {f['dest']: f for unit in self.base['unit'] for f in unit.get('file', [])}
        proven = Counter()
        for label, (unit, dest, job) in self.view_jobs().items():
            with self.subTest(job=label):
                argv = job['ProgramArguments']
                program = argv[0]
                if program.startswith(stage.SYSTEM_PROGRAMS):
                    proven['apple'] += 1
                    if program in ('/bin/sh', '/bin/bash') and argv[1] in files:
                        script = files[argv[1]]
                        self.assertEqual(script['build'], 'copy')
                        line = (ROOT / script['sources'][0]).read_bytes().split(b'\n', 1)[0]
                        self.assertIn(line, (b'#!/bin/sh', b'#!/bin/bash'))
                    continue
                self.assertIn(program, files)
                f = files[program]
                if f['build'] == 'copy':
                    # A script run directly: its #! interpreter is the program the kernel checks.
                    line = (ROOT / f['sources'][0]).read_bytes().split(b'\n', 1)[0]
                    self.assertIn(line, (b'#!/bin/sh', b'#!/bin/bash'), program)
                    proven['script'] += 1
                    continue
                # Our Mach-O: built exactly as in the installed kit from unchanged inputs, so its CDHash is in the installed
                # boot trust cache (stage.py --installed-trust adds no new hash for it).
                self.assertTrue(f['trust'])
                self.assertIn(program, old)
                before = old[program]
                self.assertEqual(f['build'], before.get('build'))
                inputs = [*f['sources'], *f['inputs'], *f['command']]
                self.assertTrue(inputs)
                self.assertEqual(sorted(f['sources']), sorted(before.get('sources', [before['source']] if 'source' in before else [])))
                self.assertTrue(unchanged([f':(glob){p}' for p in inputs]), program)
                proven['mach-o'] += 1
        print(f'view job programs: {dict(proven)}')

    def test_early_network_discovery_timeouts_are_retried_by_launchd(self):
        jobs = self.view_jobs()
        for label in ('com.unixnu.piano-airportd-kick', 'com.unixnu.piano-usbnet-address'):
            with self.subTest(job=label):
                job = jobs[label][2]
                self.assertEqual(job.get('KeepAlive'), {'SuccessfulExit': False})
                self.assertGreaterEqual(job.get('ThrottleInterval', 0), 10)
                self.assertLessEqual(job['ThrottleInterval'], 60)

    # ---- the hand-over --------------------------------------------------------------------------------------------------------

    def instrument(self, rig, *, cuts=False, btm=None):
        source = (HERE / 'install.sh').read_text()
        source = source.replace('[ -n "$R" ] || dscl', 'dscl').replace('/usr/bin/codesign', 'codesign')
        fixtures.write(rig.tmp / 'bin/dscl', '#!/bin/sh\nprintf "%s\\n" "owner 501" "other 502"\n', 0o755)
        fixtures.write(rig.tmp / 'bin/codesign', '#!/bin/sh\nexit 0\n', 0o755)
        asuser = r'''  asuser) shift; uid=$1; shift
    [ "$1 $2 $3 $4" = "sudo -H -u #$uid" ] || exit 70
    shift 4
    echo "asuser $uid $*" >> "$L/calls"
    case "$*" in
      *--configure-login-items*) printf 'main-enabled\n'; exit 0 ;;
      *--verify-login-items*) exit 0 ;;
      *pkill*) rm -f "$L/menu-running"; exit 0 ;;
      *pgrep*) test -f "$L/menu-running"; exit $? ;;
      *open*) touch "$L/menu-running"; exit 0 ;;
      *PianoMonitor*) exit 0 ;;
    esac; exit 70 ;;
'''
        launchctl = fixtures.LAUNCHCTL.replace('  *) exit 64 ;;', asuser + '  *) exit 64 ;;')
        fixtures.write(rig.tmp / 'bin/launchctl', launchctl, 0o755)
        if btm is not None:
            source = source.replace('[ -z "$R" ] && ! reboot_pending; then\n  startup_check_btm', 'true; then\n  startup_check_btm')
            fixtures.write(rig.tmp / 'bin/sfltool', '#!/bin/sh\ncat "$LAUNCHD/btm"\n', 0o755)
            (rig.tmp / 'launchd/btm').write_text(btm)
        if cuts:
            source = source.replace("trap '' HUP", "trap '' HUP\n" + CUTPOINTS, 1)
            marker = '"$STATE/sync-barrier"\n}'
            self.assertEqual(source.count(marker), 1)
            source = source.replace(marker, '"$STATE/sync-barrier" && checkpoint sync\n}')
        return fixtures.write(rig.tmp / 'instrumented-install.sh', source, 0o755)

    def stages(self):
        """The 92k file list of every launchd definition, the supervisor and its catalog, and the view stage of this kit."""
        helpers = {'piano-boot-quiet': [('/usr/local/libexec/piano-boot-quiet.sh', '0755', b'#!/bin/sh\nexit 0\n')],
                   'piano-swap-vm': [('/usr/local/libexec/piano-swap-vm', '0755', b'#!/bin/sh\nexit 0\n')]}
        shell = [('pianousb-shell', True, [(USB_SHELL, '0644', base_file('tooling/native/pianousb-shell/com.unixnu.pianousb-shell.plist'))])]
        bt_data = base_file('tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist')
        old = {}
        for unit in self.base['unit']:
            for f in unit.get('file', []):
                dest = f['dest']
                if dest == USB_SHELL or not dest.startswith(tuple(d + '/' for d in LIBRARY_DIRS)):
                    if dest not in (BINARY, CATALOG):
                        continue
                data = self.binary.read_bytes() if dest == BINARY else base_file(f['source'])
                old.setdefault(unit['name'], []).append((dest, f.get('mode', '0644'), data))
        old.setdefault('piano-bluetooth-path1', []).append((stage.BT_LEGACY_JOB, '0644', bt_data))
        old.setdefault('piano-aerial-idle-still', []).append((
            '/Library/LaunchAgents/com.unixnu.piano-aerial-idle-still.plist', '0644',
            base_file('tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-aerial-idle-still.plist')))
        new = {}
        if (HERE / 'startup-jobs/piano-aqua-handover.sh').is_file():
            new['piano-startup-aqua-handover'] = [
                (AQUA_HELPER, '0755', (HERE / 'startup-jobs/piano-aqua-handover.sh').read_bytes())]
        for unit in self.plan['units']:
            for f in unit['files']:
                if stage.view_job(f['dest']):
                    new.setdefault(unit['name'], []).append((f['dest'], '0644', (ROOT / f['sources'][0]).read_bytes()))
        new.setdefault('piano-bluetooth-path1', []).append((stage.BT_VIEW_JOB, '0644', bt_data))
        for name, files in helpers.items():
            old.setdefault(name, []).extend(files)
            new.setdefault(name, []).extend(files)
        # Model the two bundled Aqua registrations as well as their view replacements. The real first-login workers turn the
        # durable per-user profile into the old or new BTM set at the simulated boot; the app itself is a minimal sealed stub.
        bundled = {label: base_file(f'tooling/native/piano-monitor-app/LaunchAgents/{label}.plist') for label in AQUA}
        for units, worker in ((old, base_file('tooling/userland/login-items/piano-first-login.sh')),
                              (new, (HERE / 'login-items/piano-first-login.sh').read_bytes())):
            units.setdefault('piano-first-login', []).append(('/usr/local/libexec/piano-first-login', '0755', worker))
            units.setdefault('piano-monitor-app', []).append(
                ('/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor', '0755', b'#!/bin/sh\nexit 0\n'))
            for label, data in bundled.items():
                unit = 'piano-passd-policy' if 'passd' in label else 'piano-osk'
                units.setdefault(unit, []).append(
                    (f'/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/{label}.plist', '0644', data))
            units['piano-passd-policy'].append(
                ('/usr/local/libexec/piano-passd-policy', '0755', b'#!/bin/sh\nexit 0\n'))
        return ([*shell, *((n, True, f) for n, f in sorted(old.items()))],
                [*shell, *((n, True, f) for n, f in new.items())])

    def probe_boot(self, root, uid=501):
        output = subprocess.check_output([self.boot_probe, root, str(uid)], text=True, timeout=5)
        return {name: legacy == '1' for name, legacy, _ in map(str.split, output.splitlines())}

    def registration_profile(self, root, uid=501):
        """The profile first-login will apply, in its actual pending/done/failed precedence."""
        state = root / (LOGIN_STATE + '/').lstrip('/')
        for folder in ('pending', 'done', 'failed'):
            path = state / folder / str(uid)
            if path.is_file():
                text = path.read_text()
                return text.split('\n', 1)[1] if folder == 'failed' else text
        return None

    def registered_after_boot(self, root, launchd):
        """Old/new BTM sets: the boot's queued registration replaces the records carried into it."""
        path = launchd / 'btm-registered'
        registered = set(path.read_text().splitlines()) if path.is_file() else set()
        profile = self.registration_profile(root)
        if profile is not None:
            desired = set(profile.splitlines())
            for old in AQUA:
                if old + '.plist' in desired:
                    registered.add(old)
                else:
                    registered.discard(old)   # unregistered; a blocked record may remain, but it is not a runner
        return registered

    def aqua_view_active(self, root, old):
        """Python twin of piano-aqua-handover.sh, separately tested against the real shell below."""
        if not (root / AQUA_HELPER.lstrip('/')).is_file():
            return True   # the pre-fix plist has no arbitration helper
        marker = root / (STATE + '/startup-handover').lstrip('/')
        if not marker.is_file():
            return True
        direction = marker.read_text().split()[0]
        profile = self.registration_profile(root)
        if profile is None:
            registered = direction == 'upgrade'
        else:
            registered = old + '.plist' in profile.splitlines()
        return not registered

    def runners(self, root, registered):
        """The boot after a cut: view and /Library definitions, the yielding 92k supervisor, and the queued BTM profile."""
        count = Counter()
        for directory in (*VIEW_DIRS, *LIBRARY_DIRS):
            path = root / directory.lstrip('/')
            labels = set()
            for plist in sorted(path.glob('*.plist')) if path.is_dir() else ():
                label = plistlib.loads(plist.read_bytes())['Label']
                self.assertEqual(label, plist.stem)
                labels.add(label)
            for label in labels - SUPERVISORS:
                count[label] = 1   # a second definition of a loaded label is refused
        owned = self.probe_boot(root)
        for label, (scope, *_) in self.tasks.items():
            supervisor = (root / SUPERVISOR_PLISTS[scope].lstrip('/')).is_file() and (root / BINARY.lstrip('/')).is_file()
            if supervisor and not owned[label]:
                count[label] += 1
        for old, new in AQUA.items():
            if old in registered:
                count[old] += 1
            if not self.aqua_view_active(root, old):
                count[new] = 0
        return count

    def check_boot(self, root, launchd, final=None):
        self.assertEqual((root / USB_SHELL.lstrip('/')).read_bytes(), self.usb_shell)
        registered = self.registered_after_boot(root, launchd)
        count = self.runners(root, registered)
        pairs = set(AQUA) | set(AQUA.values())
        expected = (set(self.tasks) | set(EXCEPTIONS.values()) | {BLUETOOTH}) - pairs
        for label in sorted(expected):
            self.assertEqual(count[label], 1, f'{label}: {count[label]} runners')
        for old, new in AQUA.items():
            self.assertEqual(count[old] + count[new], 1,
                             f'{old}/{new}: {count[old]}+{count[new]} runners; BTM={sorted(registered)}')
        self.assertTrue(all(count[label] == 1 for label in NETWORK))
        if final == 'view':
            for old, new in AQUA.items():
                self.assertEqual((count[old], count[new]), (0, 1))
            self.assertFalse([p for d in LIBRARY_DIRS for p in (root / d.lstrip('/')).glob('com.unixnu.piano*')
                              if p.name != Path(USB_SHELL).name])
            self.assertFalse((root / BINARY.lstrip('/')).exists())
        elif final == '92k':
            for old, new in AQUA.items():
                self.assertEqual((count[old], count[new]), (1, 0))
            self.assertFalse([p for d in VIEW_DIRS for p in (root / d.lstrip('/')).glob('*')])
            self.assertTrue(all((root / p.lstrip('/')).is_file() for p in SUPERVISOR_PLISTS.values()))

    def installed(self, rig, units):
        for _, _, files in units:
            for dest, _, data in files:
                self.assertEqual(rig.root(dest).read_bytes(), data, dest)

    def test_upgrade_and_rollback_keep_one_runner_per_task_at_every_cut(self):
        old_units, new_units = self.stages()
        rig = fixtures.Rig(self.tmp / 'cuts', '/bin/sh')
        installer = self.instrument(rig, cuts=True)
        (rig.tmp / 'launchd/loaded').write_text('gui/0\ngui/501\n')
        (rig.tmp / 'launchd/btm-registered').write_text('\n'.join(AQUA) + '\n')
        old_stage = rig.files(old_units)
        rc, log = rig.run('--live', installer, timeout=300)   # the installed 92k layout
        self.assertEqual(rc, 0, log)
        self.installed(rig, old_units)
        self.check_boot(rig.root('/'), rig.tmp / 'launchd', '92k')
        shell = rig.root(USB_SHELL).read_bytes()
        new_stage = rig.files(new_units)

        def restore(snapshot):
            for name in ('root', 'launchd'):
                shutil.rmtree(rig.tmp / name)
                shutil.copytree(snapshot / name, rig.tmp / name, symlinks=True)

        counts, resumed = {}, {}
        for direction, tree, units, final in (('upgrade', new_stage, new_units, 'view'),
                                              ('rollback', old_stage, old_units, '92k')):
            with self.subTest(direction=direction):
                start = self.tmp / f'{direction}-start'
                for name in ('root', 'launchd'):
                    shutil.copytree(rig.tmp / name, start / name, symlinks=True)
                cuts = self.tmp / f'{direction}-cuts'
                cuts.mkdir()
                stage.sync_tree(rig.tmp / 'stage', tree)
                rig.env['CUTS'] = str(cuts)
                rc, log = rig.run('--live', installer, timeout=300)
                del rig.env['CUTS']
                self.assertEqual(rc, 0, log)
                self.assertIn(f'startup hand-over ({direction}): complete; reboot to start the new layout', log)
                # The running boot is left alone: no job of ours is loaded, unloaded or restarted.
                self.assertFalse([c for c in rig.calls if c.split()[0] in ('bootstrap', 'bootout', 'kickstart', 'kill')
                                  and 'com.unixnu.piano' in c], rig.calls)
                self.installed(rig, units)
                self.check_boot(rig.root('/'), rig.tmp / 'launchd', final)
                self.assertEqual(rig.root(USB_SHELL).read_bytes(), shell)
                rc, log = rig.run('--check', installer)
                self.assertEqual(rc, 0, log)
                result = self.tmp / f'{direction}-result'
                for name in ('root', 'launchd'):
                    shutil.copytree(rig.tmp / name, result / name, symlinks=True)
                steps = (cuts / 'steps').read_text().splitlines()
                counts[direction] = len(steps)
                self.assertTrue(any('/startup-retired/' in step for step in steps))
                # The boot model at every cut; the installer resumes from every durable barrier and every fifth other cut.
                resumed[direction] = 0
                for index, step in enumerate(steps, 1):
                    with self.subTest(cut=index, step=step.removeprefix(str(rig.root('/')))):
                        snapshot = cuts / str(index)
                        self.check_boot(snapshot / 'root', snapshot / 'launchd')
                        if step != 'sync' and index % 5:
                            continue
                        resumed[direction] += 1
                        restore(snapshot)
                        rc, log = rig.run('--live', installer, timeout=300)
                        self.assertEqual(rc, 0, log)
                        self.installed(rig, units)
                        self.check_boot(rig.root('/'), rig.tmp / 'launchd', final)
                # Kill the real installer at its first retirement and resume from what it left.
                restore(start)
                killed = self.tmp / f'{direction}-killed'
                killed.mkdir()
                first = next(i for i, step in enumerate(steps, 1) if '/startup-retired/' in step)
                rig.env.update(CUTS=str(killed), CUT_AT=str(first))
                rc, log = rig.run('--live', installer, timeout=300)
                del rig.env['CUTS'], rig.env['CUT_AT']
                self.assertEqual(rc, -signal.SIGKILL, log)
                self.check_boot(rig.root('/'), rig.tmp / 'launchd')
                rc, log = rig.run('--live', installer, timeout=300)
                self.assertEqual(rc, 0, log)
                self.check_boot(rig.root('/'), rig.tmp / 'launchd', final)
                self.assertFalse([c for c in rig.calls if '--configure-login-items' in c],
                                 'a hand-over must not change live BTM registrations: ' + repr(rig.calls))
                restore(result)
        # Again forward after the rollback: the earlier retirements stay, under dated names.
        stage.sync_tree(rig.tmp / 'stage', new_stage)
        rc, log = rig.run('--live', installer, timeout=300)
        self.assertEqual(rc, 0, log)
        self.check_boot(rig.root('/'), rig.tmp / 'launchd', 'view')
        retired = rig.root(STATE + '/startup-retired')
        self.assertTrue(list(retired.glob('Library/LaunchDaemons/com.unixnu.piano-system-support.plist.*')))
        print(f'startup hand-over cuts: {counts["upgrade"]} upgrade + {counts["rollback"]} rollback booted, '
              f'{resumed["upgrade"]} + {resumed["rollback"]} resumed, 2 actual SIGKILLs')

    def test_aqua_arbitration_executes_exactly_the_registration_profiles_runner(self):
        script = HERE / 'startup-jobs/piano-aqua-handover.sh'
        cases = [
            ('complete', None, None, True),
            ('upgrade-old-pending', 'upgrade', ('pending', 'com.unixnu.piano-osk-watch.plist\nmain\n'), False),
            ('upgrade-new-pending', 'upgrade', ('pending', 'main\n'), True),
            ('upgrade-new-done', 'upgrade', ('done', 'main\n'), True),
            ('upgrade-new-failed', 'upgrade', ('failed', 'failed today exit 1\nmain\n'), True),
            ('upgrade-no-profile', 'upgrade', None, False),
            ('rollback-new-pending', 'rollback', ('pending', 'main\n'), True),
            ('rollback-old-pending', 'rollback', ('pending', 'com.unixnu.piano-osk-watch.plist\nmain\n'), False),
            ('rollback-old-done', 'rollback', ('done', 'com.unixnu.piano-osk-watch.plist\nmain\n'), False),
            ('rollback-no-profile', 'rollback', None, True),
        ]
        for name, direction, profile, expected in cases:
            with self.subTest(case=name):
                root = self.tmp / 'wrapper' / name
                state = root / (STATE + '/').lstrip('/')
                state.mkdir(parents=True)
                if direction:
                    (state / 'startup-handover').write_text(direction + ' boot\n')
                if profile:
                    folder, text = profile
                    (state / 'login-items' / folder).mkdir(parents=True)
                    (state / 'login-items' / folder / str(os.getuid())).write_text(text)
                target = root / 'target.sh'
                target.write_text('#!/bin/sh\nprintf ran >> "$PIANO_WRAPPER_LOG"\n')
                target.chmod(0o755)
                log = root / 'ran'
                result = subprocess.run(['/bin/sh', str(script), 'com.unixnu.piano-osk-watch.plist', str(target)],
                                        env={**os.environ, 'PIANO_USERLAND_ROOT': str(root), 'PIANO_WRAPPER_LOG': str(log)},
                                        capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(log.exists(), expected)

    def load_view_jobs(self, rig):
        loaded = {'gui/0', 'gui/501', 'system/com.unixnu.pianousb-shell', f'system/{BLUETOOTH}'}
        for label, (_unit, dest, job) in self.view_jobs().items():
            scope = job.get('LimitLoadToSessionType')
            domain = 'system' if dest.startswith(VIEW_DAEMONS + '/') else 'gui/0' if scope == 'LoginWindow' else 'gui/501'
            loaded.add(f'{domain}/{label}')
        (rig.tmp / 'launchd/loaded').write_text('\n'.join(sorted(loaded)) + '\n')

    def test_view_stage_retires_a_partial_legacy_agent_without_a_live_bootout(self):
        _, new_units = self.stages()
        rig = fixtures.Rig(self.tmp / 'partial-legacy', '/bin/sh')
        installer = self.instrument(rig)
        label = 'com.unixnu.piano-aerial-idle-still'
        legacy = '/Library/LaunchAgents/' + label + '.plist'
        data = b'''<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>com.unixnu.piano-aerial-idle-still</string>
    <key>ProgramArguments</key><array>
        <string>/bin/sh</string>
        <string>/usr/local/libexec/piano-aerial-idle-still</string>
        <string>first-login</string>
    </array>
    <key>LimitLoadToSessionType</key><string>Aqua</string>
    <key>RunAtLoad</key><true/>
</dict>
</plist>
'''
        fixtures.write(rig.root(legacy), data)
        (rig.tmp / 'launchd/loaded').write_text(f'gui/501\ngui/501/{label}\n')
        rig.files(new_units)   # no supervisor: deliberately no hand-over marker
        rc, log = rig.run('--live', installer, timeout=300)
        self.assertEqual(rc, 0, log)
        self.assertFalse([c for c in rig.calls if c.split()[0] in ('bootstrap', 'bootout', 'kickstart', 'kill')
                          and label in c], rig.calls)
        self.assertFalse([c for c in rig.calls if '--configure-login-items' in c], rig.calls)
        self.assertFalse(rig.root(legacy).exists())
        retired = rig.root(STATE + '/startup-retired' + legacy)
        self.assertEqual(retired.read_bytes(), data)

    def test_check_reports_a_leftover_definition_and_login_items_records(self):
        _, new_units = self.stages()
        allowed = self.btm_dump([(0, 'com.unixnu.pianousb-shell', 'daemon', True),
                                 (501, 'com.unixnu.piano-monitor', 'app', True),
                                 (501, 'com.unixnu.piano-osk-watch', 'bundled', False)])
        rig = fixtures.Rig(self.tmp / 'check', '/bin/sh')
        installer = self.instrument(rig, btm=allowed)
        rig.files(new_units)
        (rig.tmp / 'launchd/loaded').write_text('gui/0\ngui/501\n')
        rc, live_log = rig.run('--live', installer, timeout=300)
        self.assertEqual(rc, 0, live_log)
        self.load_view_jobs(rig)
        # The live install only queued registration. Simulate the next boot: the queue worker runs, the boot session changes,
        # and only now does --check require every loaded view path.
        worker = subprocess.run(['/bin/sh', str(rig.root('/usr/local/libexec/piano-first-login')), '--run'],
                                env=rig.env, capture_output=True, text=True, timeout=60)
        self.assertEqual((worker.returncode, worker.stdout, worker.stderr), (0, '', ''))
        (rig.tmp / 'root/private/var/db/piano-userland/startup-reboot-pending').write_text('another-boot\n')
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 0, live_log + '\nCHECK:\n' + log)
        (rig.tmp / 'launchd/btm').write_text(self.btm_dump([(0, 'com.unixnu.pianousb-shell', 'daemon', True),
                                                             (0, 'com.unixnu.piano-wifi-join', 'daemon', True)]))
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 1, log)
        self.assertIn('Login Items record com.unixnu.piano-wifi-join (daemon', log)
        (rig.tmp / 'launchd/btm').write_text(allowed)
        stray = rig.root('/Library/LaunchDaemons/com.unixnu.piano-keepawake.plist')
        fixtures.write(stray, rig.root(f'{VIEW_DAEMONS}/com.unixnu.piano-keepawake.plist').read_bytes())
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 1, log)
        self.assertIn('legacy startup definition still present', log)

    @staticmethod
    def btm_dump(records):
        groups = {}
        for uid, label, kind, allowed in records:
            groups.setdefault(uid, []).append((label, kind, allowed))
        dump = []
        for uid, rows in groups.items():
            dump.extend((f' Records for UID {uid} : (null)', ' Items:'))
            for index, (label, kind, allowed) in enumerate(rows, 1):
                item_type, value = {'daemon': ('legacy daemon', '16'), 'loose': ('legacy agent', '8'),
                                    'bundled': ('agent', '8'), 'app': ('app', '2')}[kind]
                disposition = 'enabled, allowed, notified' if allowed else 'disabled, allowed, notified'
                url = (f'file:///Applications/PianoMonitor.app/Contents/Library/LaunchAgents/{label}.plist'
                       if kind == 'bundled' else f'file:///Library/LaunchDaemons/{label}.plist')
                dump.extend((f' #{index}:', f'    Type: {item_type} (0x{int(value):02x})',
                             f'    Identifier: {value}.{label}', f'    URL: {url}',
                             f'    Disposition: [{disposition}] (0x0)'))
        return '\n'.join(dump) + '\n'


if __name__ == '__main__':
    unittest.main(verbosity=2)
