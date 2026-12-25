#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Startup jobs as launchd system jobs in the App-cryptex view (docs/startup-jobs.md).

Checks the inventory against the installed Step 3.6.92k kit (its supervisor's own task table, compiled from the 92k source), the
regression guard (no Piano job under /Library but the USB recovery shell's), the trust of every program, and the installer's
hand-over: upgrade from and rollback to the 92k file list, with a boot model at every cut of both directions."""
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import copy
import importlib.util
import os
from pathlib import Path
import plistlib
import random
import re
import shutil
import signal
import subprocess
import tempfile
import time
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
PREF_OFF = '/Library/Preferences/com.unixnu.piano.startup-disabled'
PREF_MIGRATED = '/Library/Preferences/com.unixnu.piano.startup-migrated'
KEPT = STATE + '/startup-kept'
OVERRIDES = '/private/var/db/com.apple.xpc.launchd'
SESSION_SUPERVISOR = 'com.unixnu.piano-session-support'
OSK, OSK_VIEW, OSK_LOGIN = ('com.unixnu.piano-osk-watch' + suffix for suffix in ('', '-aqua', '-loginwindow'))
ROTATED = 'com.unixnu.piano-rotated'
RUN_LIMIT = 900   # seconds for one installer run; it takes 5 to 10 on an idle Mac and over 300 beside heavy builds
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
  /bin/mkdir "$snapshot" && clone-tree "$PIANO_USERLAND_ROOT" "$snapshot/root" &&
    clone-tree "$LAUNCHD" "$snapshot/launchd" || exit 99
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
    "$STATE"/startup-reboot-pending|"$STATE/receipt.tsv"|"$STATE/pending.tsv"|\
    "$R"/Library/Preferences/com.unixnu.piano.startup-*|"$STATE"/startup-choices.tsv|"$STATE"/startup-kept)
      checkpoint "$last" ;;
  esac
}
mv() { command mv "$@" && cut_path "$@"; }
rm() { command rm "$@" && cut_path "$@"; }
launchctl() {
  command launchctl "$@" || return
  case "$1" in disable|enable) checkpoint "launchctl $*" ;; esac
}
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
        read_disabled(disabled);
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
        # The system's shasum is a perl script; the installer runs it for every file of every pass.
        digest = cls.tmp / 'shasum.c'
        digest.write_text('''
#include <CommonCrypto/CommonDigest.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc < 3 || strcmp(argv[1], "-a") || strcmp(argv[2], "256")) return 64;
    FILE *file = argc > 3 ? fopen(argv[3], "rb") : stdin;
    if (!file) { perror(argv[3]); return 1; }
    CC_SHA256_CTX context;
    unsigned char data[65536], sum[CC_SHA256_DIGEST_LENGTH];
    size_t count;
    CC_SHA256_Init(&context);
    while ((count = fread(data, 1, sizeof(data), file))) CC_SHA256_Update(&context, data, (CC_LONG)count);
    CC_SHA256_Final(sum, &context);
    for (size_t i = 0; i < sizeof(sum); i++) printf("%02x", sum[i]);
    printf("  %s\\n", argc > 3 ? argv[3] : "-");
    return 0;
}
''')
        cls.shasum = cls.tmp / 'shasum'
        compile_program(digest, cls.shasum)
        # A snapshot is one clonefile(2) of the whole tree on APFS, a copy elsewhere.
        clone = cls.tmp / 'clone-tree.c'
        clone.write_text('''
#include <sys/clonefile.h>
#include <unistd.h>
int main(int argc, char **argv) {
    if (argc != 3) return 64;
    if (!clonefile(argv[1], argv[2], CLONE_NOFOLLOW)) return 0;
    return execl("/bin/cp", "cp", "-pPR", argv[1], argv[2], (char *)0);
}
''')
        cls.clone_tree = cls.tmp / 'clone-tree'
        compile_program(clone, cls.clone_tree)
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
        if len(argv) > 4 and argv[:2] == ['/bin/sh', '-c']:   # a LoginWindow job's own switch
            return self.direct(argv[4:])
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
        shutil.copy2(self.shasum, rig.tmp / 'bin/shasum')
        shutil.copy2(self.clone_tree, rig.tmp / 'bin/clone-tree')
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
            source = source.replace('[ -z "$R" ] || return 0\n  records=', 'true\n  records=')
            source = source.replace('[ -z "$R" ] || return 0\n  dump=', 'true\n  dump=')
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
        return {name: (legacy == '1', disabled == '1') for name, legacy, disabled in map(str.split, output.splitlines())}

    def registration_profile(self, root, uid=501, folders=('pending', 'done', 'failed')):
        """The profile first-login will apply, in its actual pending/done/failed precedence."""
        state = root / (LOGIN_STATE + '/').lstrip('/')
        for folder in folders:
            path = state / folder / str(uid)
            if path.is_file():
                text = path.read_text()
                return text.split('\n', 1)[1] if folder == 'failed' else text
        return None

    def registered_after_boot(self, root, launchd):
        """Old/new BTM sets: the boot's queued registration replaces the records carried into it."""
        path = launchd / 'btm-registered'
        registered = set(path.read_text().splitlines()) if path.is_file() else set()
        profile = self.registration_profile(root, folders=('pending',))   # a finished request registers nothing again
        if profile is not None:
            desired = set(profile.splitlines())
            for old in AQUA:
                if old + '.plist' in desired:   # a switched-off record stays switched off (LoginItems.swift, requiresApproval)
                    registered.add(old)
                else:
                    registered.discard(old)   # unregistered; a blocked record may remain, but it is not a runner
        return registered

    def aqua_view_active(self, root, old, uid=501):
        """Python twin of piano-aqua-handover.sh, compared with the real shell below. It runs as the account, not as root."""
        def text(path):
            return path.read_text() if path.is_file() and path.stat().st_mode & 0o004 else None
        if not (root / AQUA_HELPER.lstrip('/')).is_file():
            return True   # the pre-fix plist has no arbitration helper
        state = root / STATE.lstrip('/')
        if not state.stat().st_mode & 0o001:
            return True   # it sees no journal at all
        if f'agent {uid} {old}.plist' in (text(root / KEPT.lstrip('/')) or '').splitlines():
            return True
        if not (state / 'startup-handover').is_file():
            kept = (root / KEPT.lstrip('/')).is_file()
            return not (kept and (root / BINARY.lstrip('/')).exists())
        marker = text(state / 'startup-handover')
        if marker is None:
            return False   # exit 1
        profile = None
        for folder in ('pending', 'done', 'failed'):
            path = state / 'login-items' / folder / str(uid)
            if all(p.stat().st_mode & 0o001 for p in (path.parent.parent, path.parent) if p.is_dir()) and path.is_file():
                profile = text(path)
                if profile is None:
                    return marker.split()[0] == 'upgrade'   # queued by the hand-over itself, under first-login's umask
                break
        if profile is None:
            return marker.split()[0] != 'upgrade'
        return old + '.plist' not in profile.splitlines()

    @staticmethod
    def lines(path):
        return set(path.read_text().splitlines()) if path.is_file() else set()

    def overrides(self, root, domain):
        """What launchd reads at the next boot: its override file, not the running launchd's answer."""
        name = 'disabled.plist' if domain == 'system' else f'disabled.{domain}.plist'
        path = root / OVERRIDES.lstrip('/') / name
        return {k for k, off in plistlib.loads(path.read_bytes()).items() if off} if path.is_file() else set()

    gates = {}

    def gate(self, job, root):
        """True when a LoginWindow job's own command finds its label in the list and does not start its program."""
        argv, listed = job['ProgramArguments'], root / PREF_OFF.lstrip('/')
        key = (*argv, listed.read_bytes() if listed.is_file() else None)
        if key not in self.gates:
            command = argv[2].replace(PREF_OFF, str(listed))
            self.gates[key] = not subprocess.check_output([*argv[:2], command, argv[3], '/bin/echo', 'runs'], timeout=10)
        return self.gates[key]

    def runners(self, root, registered, launchd, uid=501):
        """The boot after a cut: view and /Library definitions, the yielding 92k supervisor, and the queued BTM profile, each
        under its own switch (launchd overrides, Login Items, the supervisor's two files, the LoginWindow jobs' list)."""
        count = Counter()
        system, user = self.overrides(root, 'system'), self.overrides(root, uid)
        blocked = self.lines(launchd / 'btm-blocked')
        seen = set()
        for directory in (*VIEW_DIRS, *LIBRARY_DIRS):
            path = root / directory.lstrip('/')
            for plist in sorted(path.glob('*.plist')) if path.is_dir() else ():
                job = plistlib.loads(plist.read_bytes())
                label = job['Label']
                self.assertEqual(label, plist.stem)
                if label in seen:
                    continue   # a second definition of a loaded label is refused
                seen.add(label)
                scope = SCOPES[job.get('LimitLoadToSessionType')] if directory.endswith('Agents') else 'system'
                off = label in {'system': system, 'aqua': user, 'loginwindow': set()}[scope]
                off |= directory in LIBRARY_DIRS and label in blocked
                off |= any('startup-disabled' in arg for arg in job['ProgramArguments']) and self.gate(job, root)
                count[label] = 0 if off else 1
        owned = self.probe_boot(root, uid)
        for label, (scope, *_) in self.tasks.items():
            supervisor = Path(SUPERVISOR_PLISTS[scope]).stem
            running = ((root / SUPERVISOR_PLISTS[scope].lstrip('/')).is_file() and (root / BINARY.lstrip('/')).is_file()
                       and count[supervisor])
            yields, off = owned[label]
            if running and not yields and not off:
                count[label] += 1
        for supervisor in SUPERVISORS:
            del count[supervisor]
        for old, new in AQUA.items():
            if old in registered and old not in user and old not in blocked:
                count[old] += 1
            if not self.aqua_view_active(root, old, uid):
                count[new] = 0
        return count

    def tasks_on(self, root, launchd, uid=501, count=None):
        """The tasks (by view label) that run after the next boot, and that none runs twice."""
        count = Counter(count) if count else self.runners(root, self.registered_after_boot(root, launchd), launchd, uid)
        for old, new in AQUA.items():
            count[new] += count.pop(old, 0)
        self.assertFalse({k: v for k, v in count.items() if v > 1})
        return {label for label in (*self.tasks, *EXCEPTIONS.values(), BLUETOOTH, Path(USB_SHELL).stem) if count[label]}

    def lifelines(self, root, launchd, expected, calls=(), count=None):
        """The USB debug shell and the Wi-Fi / USB-network jobs: one runner each, never switched off by a step of ours. EXPECTED
        lacks a network job only where the owner had switched it off."""
        shell = Path(USB_SHELL).stem
        self.assertEqual((root / USB_SHELL.lstrip('/')).read_bytes(), self.usb_shell)
        count = count or self.runners(root, self.registered_after_boot(root, launchd), launchd)
        self.assertEqual(count[shell], 1)
        off = self.overrides(root, 'system') | self.overrides(root, 501)
        self.assertNotIn(shell, off)
        self.assertFalse([c for c in calls if shell in c and c.split()[0] in ('disable', 'enable', 'bootout')])
        for label in NETWORK:
            self.assertEqual(count[label], int(label in expected), label)
            if label in expected and calls:   # at an early cut the 92k layout may still have a stale override, which it ignores
                self.assertNotIn(label, off)
                self.assertFalse([c for c in calls if c.startswith('disable') and c.endswith('/' + label)])

    def check_boot(self, root, launchd, final=None):
        self.assertEqual((root / USB_SHELL.lstrip('/')).read_bytes(), self.usb_shell)
        registered = self.registered_after_boot(root, launchd)
        count = self.runners(root, registered, launchd)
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
        return count

    def installed(self, rig, units):
        for _, _, files in units:
            for dest, _, data in files:
                self.assertEqual(rig.root(dest).read_bytes(), data, dest)

    RESUMED = 8   # resumed cuts per direction besides those of the choice step

    def one_runner(self, direction):
        """Every cut is booted. The installer resumes from every cut up to the journal (the choice step), from its first
        retirement (a real SIGKILL) and from a fixed-seed sample of the later ones."""
        started = time.monotonic()
        old_units, new_units = self.stages()
        rig = fixtures.Rig(self.tmp / f'one-{direction}', '/bin/sh')
        installer = self.instrument(rig, cuts=True, btm=self.btm_92k())
        launchd = rig.tmp / 'launchd'
        view_records = self.btm_dump([(-2, 'com.unixnu.pianousb-shell', 'daemon', True)])   # after the view's first boot
        (launchd / 'loaded').write_text('gui/0\ngui/501\n')
        (launchd / 'btm-registered').write_text('\n'.join(AQUA) + '\n')
        rig.files(old_units)
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT, umask=0o077)   # the installed 92k layout
        self.assertEqual(rc, 0, log)
        self.installed(rig, old_units)
        self.check_boot(rig.root('/'), launchd, '92k')
        if direction == 'rollback':
            rig.files(new_units)
            rc, log = rig.run('--live', installer, timeout=RUN_LIMIT, umask=0o077)
            self.assertEqual(rc, 0, log)
            self.check_boot(rig.root('/'), launchd, 'view')
            self.boot(rig)   # its first login registers the app alone
            (launchd / 'btm').write_text(view_records)
        units, final = (new_units, 'view') if direction == 'upgrade' else (old_units, '92k')
        rig.files(units)
        # An override that is stale in the old layout, on two jobs that must never be without a runner.
        if direction == 'upgrade':
            for label in ('com.unixnu.piano-wifi-supplicant', 'com.unixnu.piano-usbnet-address'):
                subprocess.run([rig.tmp / 'bin/launchctl', 'disable', 'system/' + label], env=rig.env, check=True, timeout=20)
        start, cuts = self.tmp / f'{direction}-start', self.tmp / f'{direction}-cuts'
        self.snapshot(rig, start)
        cuts.mkdir()
        rig.env['CUTS'] = str(cuts)
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT, umask=0o077)
        del rig.env['CUTS']
        self.assertEqual(rc, 0, log)
        self.assertIn(f'startup hand-over ({direction}): complete; reboot to start the new layout', log)
        # The running boot is left alone: no job of ours is loaded, unloaded or restarted.
        self.assertFalse([c for c in rig.calls if c.split()[0] in ('bootstrap', 'bootout', 'kickstart', 'kill')
                          and 'com.unixnu.piano' in c], rig.calls)
        self.assertFalse([c for c in rig.calls if '--configure-login-items' in c], 'a hand-over must not change live BTM registrations')
        self.installed(rig, units)
        self.check_boot(rig.root('/'), launchd, final)
        self.lifelines(rig.root('/'), launchd, self.everything(), rig.calls)
        (launchd / 'btm').write_text(view_records if final == 'view' else self.btm_92k())
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 0, log)
        steps = (cuts / 'steps').read_text().splitlines()
        journal = next(i for i, step in enumerate(steps, 1) if step.endswith('/startup-handover'))
        for index, step in enumerate(steps, 1):
            with self.subTest(cut=index, step=step.removeprefix(str(rig.root('/')))):
                count = self.check_boot(cuts / str(index) / 'root', cuts / str(index) / 'launchd')
                self.lifelines(cuts / str(index) / 'root', cuts / str(index) / 'launchd', self.everything(), count=count)
        later = range(journal + 1, len(steps) + 1)
        chosen = [*range(1, journal + 1), *sorted(random.Random(1224).sample(later, self.RESUMED))]

        def resume(twin, _index):
            rc, log = twin.run('--live', installer, timeout=RUN_LIMIT, umask=0o077)
            self.assertEqual(rc, 0, log)
            self.installed(twin, units)
            self.check_boot(twin.root('/'), twin.tmp / 'launchd', final)

        resumed = self.resume_all(rig, [(i, steps[i - 1], cuts / str(i)) for i in chosen], resume)
        # Kill the real installer at its first retirement and resume from what it left.
        self.restore(rig, start)
        killed = self.tmp / f'{direction}-killed'
        killed.mkdir()
        first = next(i for i, step in enumerate(steps, 1) if '/startup-retired/' in step)
        rig.env.update(CUTS=str(killed), CUT_AT=str(first))
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT, umask=0o077)
        del rig.env['CUTS'], rig.env['CUT_AT']
        self.assertEqual(rc, -signal.SIGKILL, log)
        self.check_boot(rig.root('/'), launchd)
        resume(rig, 0)
        print(f'one runner, {direction}: {len(steps)} cuts booted, {resumed} resumed ({journal} of the choice step), 1 actual SIGKILL, '
              f'{time.monotonic() - started:.0f} s')
        return rig, installer

    def test_upgrade_keeps_one_runner_per_task_at_every_cut(self):
        self.one_runner('upgrade')

    def test_rollback_keeps_one_runner_per_task_at_every_cut(self):
        rig, installer = self.one_runner('rollback')
        # Again forward after the rollback: the earlier retirements stay, under dated names.
        rig.files(self.stages()[1])
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT)
        self.assertEqual(rc, 0, log)
        self.check_boot(rig.root('/'), rig.tmp / 'launchd', 'view')
        retired = rig.root(STATE + '/startup-retired')
        self.assertTrue(list(retired.glob('Library/LaunchDaemons/com.unixnu.piano-system-support.plist.*')))

    # ---- the owner's choices ------------------------------------------------------------------------------------------------------

    def clone(self, rig, snapshot, name):
        """RIG on a copy of SNAPSHOT in its own directory, so interrupted runs resume beside each other."""
        twin = copy.copy(rig)
        twin.tmp = self.tmp / 'clones' / name
        shutil.rmtree(twin.tmp, ignore_errors=True)
        for part in ('root', 'launchd'):
            self.copy_tree(snapshot / part, twin.tmp / part)
        for part in ('stage', 'bin'):
            self.copy_tree(rig.tmp / part, twin.tmp / part)
        twin.env = {k: v.replace(str(rig.tmp), str(twin.tmp)) for k, v in rig.env.items()}
        return twin

    def resume_all(self, rig, cases, body):
        """BODY(twin, index) for every (index, step, snapshot) of CASES, four at a time; each outcome is its own subtest."""
        def run(case):
            index, _step, snapshot = case
            twin = self.clone(rig, snapshot, f'{snapshot.parent.name}-{index}')
            try:
                body(twin, index)
            finally:
                shutil.rmtree(twin.tmp)
        with ThreadPoolExecutor(4) as pool:
            results = [(case, pool.submit(run, case)) for case in cases]
        for (index, step, _), result in results:
            with self.subTest(resumed=index, step=step.removeprefix(str(rig.root('/')))):
                result.result()
        return len(results)

    def copy_tree(self, source, target):
        target.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([self.clone_tree, source, target], check=True, timeout=60)

    def snapshot(self, rig, to):
        shutil.rmtree(to, ignore_errors=True)
        for name in ('root', 'launchd'):
            self.copy_tree(rig.tmp / name, to / name)

    def restore(self, rig, snapshot):
        for name in ('root', 'launchd'):
            shutil.rmtree(rig.tmp / name)
            self.copy_tree(snapshot / name, rig.tmp / name)

    def installed_92k(self, name):
        """A tablet that runs the 92k layout: both agents registered for uid 501, nothing switched off."""
        rig = fixtures.Rig(self.tmp / name, '/bin/sh')
        installer = self.instrument(rig, cuts=True, btm='')
        old_units, new_units = self.stages()
        self.old_stage = rig.files(old_units)
        (rig.tmp / 'launchd/loaded').write_text('gui/0\ngui/501\n')
        (rig.tmp / 'launchd/btm').write_text(self.btm_92k())
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT)
        self.assertEqual(rc, 0, log)
        self.boot(rig)
        (rig.tmp / 'launchd/btm-registered').write_text('\n'.join(AQUA) + '\n')
        self.new_stage = rig.files(new_units)
        return rig, installer

    def boot(self, rig):
        """The next boot: the queued registration is done, and the boot session is another one."""
        registered = self.registered_after_boot(rig.root('/'), rig.tmp / 'launchd')
        (rig.tmp / 'launchd/btm-registered').write_text(''.join(sorted(x + '\n' for x in registered)))
        state = rig.root(LOGIN_STATE)
        for f in (state / 'pending').glob('*'):
            f.replace(state / 'done' / f.name)
        pending = rig.root(STATE + '/startup-reboot-pending')
        if pending.exists():
            pending.write_text('another-boot\n')

    def btm_92k(self, registered=tuple(AQUA), blocked=(), unregistered=()):
        rows = [(-2, 'com.unixnu.piano-' + n, 'daemon') for n in ('system-support', 'bluetooth-path1', 'lw-quiet', 'power-settings', 'wifi-join')]
        rows += [(-2, 'com.unixnu.pianousb-shell', 'daemon')]
        rows += [(uid, 'com.unixnu.piano-' + n, 'loose') for uid in (248, 501) for n in ('loginwindow-support', 'osk-watch-loginwindow')]
        rows += [(501, SESSION_SUPERVISOR, 'loose'), (501, 'com.unixnu.piano-monitor', 'app')]
        rows += [(501, label, 'bundled') for label in registered]
        rows += [(501, label, 'bundled') for label in unregistered]
        return self.btm_dump([(uid, label, kind, 'unregistered' if label in unregistered else label not in blocked)
                              for uid, label, kind in rows])

    def apply(self, rig, installer, tree, direction, expected, *, cuts=False):
        """Install TREE; the tasks in EXPECTED, and only they, run after the boot that follows (at every cut with CUTS)."""
        stage.sync_tree(rig.tmp / 'stage', tree)
        folder = rig.tmp / f'{direction}-cuts'
        if cuts:
            shutil.rmtree(folder, ignore_errors=True)
            folder.mkdir()
            rig.env['CUTS'] = str(folder)
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT, umask=0o077)   # as apply-update.sh runs it
        rig.env.pop('CUTS', None)
        self.assertEqual(rc, 0, log)
        self.assertIn(f'startup hand-over ({direction}): complete', log)
        self.assertFalse([c for c in rig.calls if c.split()[0] in ('bootstrap', 'bootout', 'kickstart', 'kill')
                          and 'com.unixnu.piano-' in c], rig.calls)
        self.assertEqual(self.tasks_on(rig.root('/'), rig.tmp / 'launchd'), expected, log)
        self.lifelines(rig.root('/'), rig.tmp / 'launchd', expected, rig.calls)
        steps = (folder / 'steps').read_text().splitlines() if cuts else []
        for index, step in enumerate(steps, 1):
            with self.subTest(direction=direction, cut=index, step=step.removeprefix(str(rig.root('/')))):
                root, launchd = folder / str(index) / 'root', folder / str(index) / 'launchd'
                count = self.runners(root, self.registered_after_boot(root, launchd), launchd)
                self.assertEqual(self.tasks_on(root, launchd, count=count), expected)
                self.lifelines(root, launchd, expected, count=count)
        return steps

    def everything(self):
        return set(self.tasks) | set(EXCEPTIONS.values()) | {BLUETOOTH, Path(USB_SHELL).stem}

    def test_pad2_rotation_and_keyboard_watcher_stay_off_through_upgrade_and_rollback(self):
        # Measured on pad2 (92l): rotation off by the saved startup preference, no Login Items record of the two bundled agents.
        rig, installer = self.installed_92k('pad2')
        launchd = rig.tmp / 'launchd'
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), self.everything())
        migrated = (f'system com.unixnu.piano-keepawake enabled\ngui/501 {ROTATED} disabled\n'
                    'gui/501 com.unixnu.piano-slim-session enabled\ngui/0 com.unixnu.piano-rotated-loginwindow enabled\n').encode()
        fixtures.write(rig.root(PREF_MIGRATED), migrated)
        (launchd / 'btm-registered').write_text('')
        (launchd / 'btm').write_text(self.btm_92k(registered=()))
        off = {ROTATED, *AQUA.values()}
        expected = self.everything() - off
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        stage.sync_tree(rig.tmp / 'stage', self.new_stage)
        rc, log = rig.run('--check', installer)   # before the upgrade: the old layout's own state
        self.assertIn(f'startup task {ROTATED}: off for 1 of 2 accounts (uid 501: owner preference startup-migrated: disabled)', log)
        self.assertIn(f'startup task {OSK_VIEW}: off for 1 of 2 accounts (uid 501: not registered in Login Items)', log)
        self.assertIn('startup task com.unixnu.piano-keepawake: on ', log)
        steps = self.apply(rig, installer, self.new_stage, 'upgrade', expected, cuts=True)
        self.assertTrue(steps)
        self.boot(rig)
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        loaded = self.load_view_jobs(rig, off)
        (launchd / 'btm').write_text(self.btm_dump([(-2, 'com.unixnu.pianousb-shell', 'daemon', True)]))
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 0, log)
        rows = [line for line in log.splitlines() if line.startswith('piano-userland: startup task ')]
        self.assertEqual(len(rows), 35)   # the 34 tasks and the Bluetooth runtime's
        self.assertEqual(sum(': off ' in row for row in rows), 3)
        self.assertIn(f'startup task {ROTATED}: off for 1 of 2 accounts (uid 501: owner preference startup-migrated: disabled; '
                      f'on again: sudo launchctl enable user/501/{ROTATED})', log)
        self.assertNotIn('pianousb-shell: off', log)
        steps += self.apply(rig, installer, self.old_stage, 'rollback', expected, cuts=True)
        self.assertEqual(rig.root(PREF_MIGRATED).read_bytes(), migrated)
        self.assertFalse(rig.root(PREF_OFF).exists())
        self.boot(rig)
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        self.assertTrue(loaded)
        print(f'pad2 choices: {len(steps)} cuts booted')

    def test_every_source_of_an_off_state_is_carried_over_and_back(self):
        rig, installer = self.installed_92k('sources')
        launchd = rig.tmp / 'launchd'
        disabled = b'com.unixnu.piano-keepawake\ncom.unixnu.piano-coreimage-restore'   # no newline at the end: byte-equal later
        migrated = (b'system com.unixnu.piano-brightness-sync default-off\ngui/0 com.unixnu.piano-rotated-loginwindow disabled\n'
                    b'gui/502 com.unixnu.piano-slim-session pending\n')
        fixtures.write(rig.root(PREF_OFF), disabled)
        fixtures.write(rig.root(PREF_MIGRATED), migrated)
        blocked = ('com.unixnu.piano-wifi-join', OSK_LOGIN)
        (launchd / 'btm').write_text(self.btm_92k(blocked=blocked))
        (launchd / 'btm-blocked').write_text('\n'.join(blocked) + '\n')
        launchctl = lambda *a: subprocess.run([rig.tmp / 'bin/launchctl', *a], env=rig.env, check=True, timeout=20)
        launchctl('disable', 'system/com.unixnu.piano-lw-quiet')
        launchctl('disable', f'user/501/{OSK}')
        launchctl('disable', 'system/com.unixnu.piano-airplay-420')   # stale: the supervisor runs this task all the same
        (launchd / 'override-delay').write_text('1')   # launchd's file follows its answer
        off = {'com.unixnu.piano-' + n for n in ('keepawake', 'coreimage-restore', 'brightness-sync', 'rotated-loginwindow', 'wifi-join', 'lw-quiet')}
        off |= {OSK_VIEW, OSK_LOGIN}
        expected = self.everything() - off
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        other = expected - {'com.unixnu.piano-slim-session'}   # uid 502, its session tasks
        session = {label for label, row in self.tasks.items() if row[0] == 'aqua'} - {'com.unixnu.piano-aerial-idle-still'}   # its own job here
        self.assertEqual(self.tasks_on(rig.root('/'), launchd, 502) & session, other & session)
        self.apply(rig, installer, self.new_stage, 'upgrade', expected, cuts=True)
        self.boot(rig)
        (launchd / 'btm-blocked').write_text('')   # the records of the retired plists are gone with them
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        self.assertEqual(self.tasks_on(rig.root('/'), launchd, 502) & session, other & session)
        self.load_view_jobs(rig, off)
        (launchd / 'btm').write_text(self.btm_dump([(-2, 'com.unixnu.pianousb-shell', 'daemon', True)]))
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 0, log)
        for label, why in (('com.unixnu.piano-keepawake', 'owner preference startup-disabled'),
                           ('com.unixnu.piano-brightness-sync', 'owner preference startup-migrated: default-off'),
                           ('com.unixnu.piano-wifi-join', 'Login Items switch'), ('com.unixnu.piano-lw-quiet', 'launchctl disable'),
                           (OSK_LOGIN, 'Login Items switch'),
                           ('com.unixnu.piano-slim-session', '1 of 2 accounts (uid 502: owner preference startup-migrated: pending')):
            row = next(line for line in log.splitlines() if f'startup task {label}: ' in line)
            self.assertIn(why, row)
            self.assertIn('on again: ', row)
        self.apply(rig, installer, self.old_stage, 'rollback', expected, cuts=True)
        self.boot(rig)
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        self.assertEqual(self.tasks_on(rig.root('/'), launchd, 502) & session, other & session)
        self.assertEqual(rig.root(PREF_MIGRATED).read_bytes(), migrated)
        # The one task whose old switch cannot be put back (a Login Items record) keeps its view job and its line; the rest is equal.
        self.assertEqual(rig.root(PREF_OFF).read_bytes(), disabled + b'\n' + OSK_LOGIN.encode() + b'\n')
        self.assertEqual([p.stem for d in VIEW_DIRS for p in rig.root(d).glob('*')], [OSK_LOGIN])
        # The old installer's next run keeps that view job, and a second upgrade still finds every choice.
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT)
        self.assertEqual(rc, 0, log)
        self.assertNotIn('hand-over (rollback)', log)
        (launchd / 'btm').write_text(self.btm_92k())
        self.apply(rig, installer, self.new_stage, 'upgrade', expected)

    def test_a_choice_changed_in_the_view_layout_is_the_one_rolled_back(self):
        rig, installer = self.installed_92k('changed')
        launchd = rig.tmp / 'launchd'
        keepawake, brightness = 'com.unixnu.piano-keepawake', 'com.unixnu.piano-brightness-sync'
        fixtures.write(rig.root(PREF_OFF), f'{keepawake}\n{brightness}\n'.encode())
        fixtures.write(rig.root(PREF_MIGRATED), f'gui/501 {ROTATED} disabled\ngui/502 {ROTATED} disabled\n'.encode())
        everything = self.everything()
        self.apply(rig, installer, self.new_stage, 'upgrade', everything - {ROTATED, keepawake, brightness})
        self.boot(rig)
        launchctl = lambda *a: subprocess.run([rig.tmp / 'bin/launchctl', *a], env=rig.env, check=True, timeout=20)
        for service in (f'user/501/{ROTATED}', f'system/{keepawake}'):
            launchctl('enable', service)
        for service in ('system/com.unixnu.piano-swap-vm', 'user/501/com.unixnu.piano-passd-policy-aqua'):
            launchctl('disable', service)
        login = 'com.unixnu.piano-rotated-loginwindow'
        with rig.root(PREF_OFF).open('a') as f:
            f.write(login + '\n')
        off = {brightness, 'com.unixnu.piano-swap-vm', 'com.unixnu.piano-passd-policy-aqua', login}
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), everything - off)
        self.apply(rig, installer, self.old_stage, 'rollback', everything - off, cuts=True)
        self.assertEqual(rig.root(PREF_OFF).read_text(), brightness + '\n')
        self.assertEqual(rig.root(PREF_MIGRATED).read_text(),
                         f'gui/501 {ROTATED} enabled\ngui/502 {ROTATED} disabled\n'
                         f'system com.unixnu.piano-swap-vm disabled\ngui/0 {login} disabled\n')
        self.boot(rig)
        self.apply(rig, installer, self.new_stage, 'upgrade', everything - off)

    def test_a_supervisor_that_is_off_keeps_its_tasks_off(self):
        rig, installer = self.installed_92k('supervisor')
        start = self.tmp / 'supervisor-start'
        self.snapshot(rig, start)
        launchd = rig.tmp / 'launchd'
        session = {label for label, row in self.tasks.items() if row[0] == 'aqua'} - {'com.unixnu.piano-aerial-idle-still'}   # its own job here
        expected = self.everything() - session
        for how in ('Login Items', 'launchctl'):
            with self.subTest(how=how):
                self.restore(rig, start)
                if how == 'launchctl':
                    subprocess.run([rig.tmp / 'bin/launchctl', 'disable', f'user/501/{SESSION_SUPERVISOR}'], env=rig.env, check=True, timeout=20)
                else:
                    (launchd / 'btm').write_text(self.btm_92k(blocked=(SESSION_SUPERVISOR,)))
                    (launchd / 'btm-blocked').write_text(SESSION_SUPERVISOR + '\n')
                self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
                self.apply(rig, installer, self.new_stage, 'upgrade', expected)
                self.boot(rig)
                (launchd / 'btm-blocked').write_text('')
                self.apply(rig, installer, self.old_stage, 'rollback', expected)
                self.assertEqual(rig.root(PREF_MIGRATED).exists(), how == 'Login Items')

    def test_without_a_session_the_account_keeps_its_choice(self):
        # An install as root with nobody logged in: no gui/501, and no user/501 until the override makes it.
        rig, installer = self.installed_92k('no-session')
        launchd = rig.tmp / 'launchd'
        source = installer.read_text()
        installer.write_text(source.replace('stat -f %u "$R/dev/console"', 'echo 88'))
        fixtures.write(rig.root(PREF_MIGRATED), f'gui/501 {ROTATED} disabled\n'.encode())
        (launchd / 'loaded').write_text('')
        (launchd / 'no-user-domain').write_text('')
        self.apply(rig, installer, self.new_stage, 'upgrade', self.everything() - {ROTATED})
        self.assertIn(f'disable user/501/{ROTATED}', rig.calls)
        self.assertFalse((launchd / 'no-user-domain').exists())
        # Already off in launchd's file of an account whose domain does not exist: read from the file.
        (launchd / 'no-user-domain').write_text('')
        self.apply(rig, installer, self.old_stage, 'rollback', self.everything() - {ROTATED})

    def test_an_unreadable_or_unrecorded_choice_changes_no_startup_job(self):
        rig, installer = self.installed_92k('refused')
        start = self.tmp / 'refused-start'
        fixtures.write(rig.root(PREF_MIGRATED), f'gui/501 {ROTATED} disabled\n'.encode())
        self.snapshot(rig, start)
        jobs = lambda: {p: p.read_bytes() for d in (*LIBRARY_DIRS, *VIEW_DIRS) for p in rig.root(d).glob('*')}
        before = jobs()
        for name, text, message in (('override-delay', 'never', 'launchd did not record the startup choices on disk'),
                                    ('btm', '', 'Login Items state could not be read')):
            with self.subTest(cause=name):
                self.restore(rig, start)
                (rig.tmp / 'launchd' / name).write_text(text)
                rc, log = rig.run('--live', installer, timeout=RUN_LIMIT)
                self.assertEqual(rc, 1, log)
                self.assertIn(message, log)
                self.assertEqual(jobs(), before)
                self.assertFalse(rig.root(STATE + '/startup-handover').exists())

    def test_an_interrupted_hand_over_reversed_keeps_the_choices(self):
        rig, installer = self.installed_92k('reversed')
        launchd = rig.tmp / 'launchd'
        migrated = f'gui/501 {ROTATED} disabled\ngui/0 com.unixnu.piano-rotated-loginwindow disabled\n'.encode()
        fixtures.write(rig.root(PREF_MIGRATED), migrated)
        (launchd / 'btm-registered').write_text(OSK.replace('osk-watch', 'passd-policy') + '\n')
        (launchd / 'btm').write_text(self.btm_92k(registered=('com.unixnu.piano-passd-policy',)))
        expected = self.everything() - {ROTATED, 'com.unixnu.piano-rotated-loginwindow', OSK_VIEW}
        resumed = 0
        for direction, back, there, home in (('upgrade', 'rollback', self.new_stage, self.old_stage),
                                             ('rollback', 'upgrade', self.old_stage, self.new_stage)):
            steps = self.apply(rig, installer, there, direction, expected, cuts=True)
            result = self.tmp / f'reversed-{direction}'
            self.snapshot(rig, result)
            cuts = rig.tmp / f'{direction}-cuts'
            # Before the journal nothing has begun, after it nothing is left to reverse.
            cases = [(i, step, cuts / str(i)) for i, step in enumerate(steps, 1)
                     if (cuts / str(i) / 'root' / (STATE + '/startup-handover').lstrip('/')).exists()]

            def reverse(twin, _index):
                self.apply(twin, installer, home, back, expected)
                if back == 'rollback':
                    self.assertEqual(twin.root(PREF_MIGRATED).read_bytes(), migrated)
                    self.assertFalse(twin.root(PREF_OFF).exists())

            resumed += self.resume_all(rig, cases[::max(1, len(cases) // 8)], reverse)
            self.restore(rig, result)
            self.boot(rig)
        self.assertGreater(resumed, 6)

    # One row per case of docs/startup-jobs.md "Owner choices": task, facts besides the account and the task, expected why.
    TRUTH = (
        # the supervisor's tasks: its two files, then its own switches; a launchd override of the task's own label is stale
        ('S1', 'keepawake', ['supervisor'], None),
        ('S2', 'keepawake', ['supervisor', 'pref com.unixnu.piano-keepawake'], 'owner preference startup-disabled'),
        ('S3', 'keepawake', ['supervisor', 'migrated system com.unixnu.piano-keepawake default-off'], 'owner preference startup-migrated: default-off'),
        ('S4', 'keepawake', ['supervisor', 'override system com.unixnu.piano-keepawake disabled'], None),
        ('S5', 'keepawake', ['supervisor', 'override system com.unixnu.piano-system-support disabled'],
         'launchctl disable of its supervisor com.unixnu.piano-system-support'),
        ('S6', 'keepawake', ['supervisor', 'btm-read', 'btm -2 com.unixnu.piano-system-support daemon blocked switched-off'],
         'Login Items switch of its supervisor com.unixnu.piano-system-support'),
        ('S7', 'rotated', ['supervisor', 'migrated gui/501 com.unixnu.piano-rotated unregistered'], 'owner preference startup-migrated: unregistered'),
        ('S8', 'rotated', ['supervisor', 'migrated gui/502 com.unixnu.piano-rotated disabled'], None),
        ('S9', 'rotated-loginwindow', ['supervisor', 'migrated gui/0 com.unixnu.piano-rotated-loginwindow pending'],
         'owner preference startup-migrated: pending'),
        # a job with its own /Library plist: launchd's override, then its Login Items record
        ('P1', 'wifi-join', ['plist com.unixnu.piano-wifi-join', 'supervisor', 'pref com.unixnu.piano-wifi-join'], None),
        ('P2', 'wifi-join', ['plist com.unixnu.piano-wifi-join', 'override system com.unixnu.piano-wifi-join disabled'], 'launchctl disable'),
        ('P3', 'wifi-join', ['plist com.unixnu.piano-wifi-join', 'btm-read', 'btm -2 com.unixnu.piano-wifi-join daemon blocked switched-off'],
         'Login Items switch'),
        ('P4', 'wifi-join', ['plist com.unixnu.piano-wifi-join', 'btm-read'], None),
        # the two agents in Piano Monitor's bundle: override, record, then the account's saved request
        *(('B1' + p[0], 'osk-watch-aqua', ['bundled com.unixnu.piano-osk-watch', 'btm-read', 'btm 501 com.unixnu.piano-osk-watch bundled-agent enabled allowed',
           'override user/501 com.unixnu.piano-osk-watch disabled', *p[1]], 'launchctl disable') for p in (('a', ()), ('b', ('profile 501 pending -', 'profile 501 pending com.unixnu.piano-osk-watch')))),
        *(('B2' + n, 'osk-watch-aqua', ['bundled com.unixnu.piano-osk-watch', 'btm-read', 'btm 501 com.unixnu.piano-osk-watch bundled-agent blocked switched-off', *p],
           'Login Items switch') for n, p in (('a', ()), ('b', ('profile 501 pending -', 'profile 501 pending com.unixnu.piano-osk-watch')),
                                              ('c', ('profile 501 done -', 'profile 501 done com.unixnu.piano-osk-watch')))),
        ('B3', 'osk-watch-aqua', ['bundled com.unixnu.piano-osk-watch', 'btm-read', 'btm 501 com.unixnu.piano-osk-watch bundled-agent enabled allowed'], None),
        ('B4', 'osk-watch-aqua', ['bundled com.unixnu.piano-osk-watch', 'btm-read', 'btm 501 com.unixnu.piano-osk-watch bundled-agent blocked unregistered',
                                  'profile 501 pending -', 'profile 501 pending com.unixnu.piano-osk-watch'], None),
        ('B5', 'osk-watch-aqua', ['bundled com.unixnu.piano-osk-watch', 'btm-read', 'btm 501 com.unixnu.piano-osk-watch bundled-agent blocked unregistered',
                                  'profile 501 done -', 'profile 501 done com.unixnu.piano-osk-watch'], 'not registered in Login Items'),
        ('B6', 'osk-watch-aqua', ['bundled com.unixnu.piano-osk-watch', 'btm-read', 'profile 501 pending -', 'profile 501 pending com.unixnu.piano-osk-watch'], None),
        ('B7', 'osk-watch-aqua', ['bundled com.unixnu.piano-osk-watch', 'btm-read'], None),
        ('B8', 'osk-watch-aqua', ['bundled com.unixnu.piano-osk-watch', 'btm-read', 'profile 501 done -', 'profile 501 done com.unixnu.piano-osk-watch'],
         'not registered in Login Items'),
        # a view job a rollback kept: the view's own switch, whatever the old layout's sources say
        ('K1', 'wifi-join', ['kept com.unixnu.piano-wifi-join', 'plist com.unixnu.piano-wifi-join', 'btm-read',
                             'btm -2 com.unixnu.piano-wifi-join daemon blocked switched-off'], None),
        ('K2', 'wifi-join', ['kept com.unixnu.piano-wifi-join', 'plist com.unixnu.piano-wifi-join', 'override system com.unixnu.piano-wifi-join disabled'], 'launchctl disable'),
        ('K3', 'osk-watch-aqua', ['kept com.unixnu.piano-osk-watch-aqua', 'agent 501 com.unixnu.piano-osk-watch', 'bundled com.unixnu.piano-osk-watch',
                                  'override user/501 com.unixnu.piano-osk-watch disabled'], None),
        ('K4', 'osk-watch-loginwindow', ['kept com.unixnu.piano-osk-watch-loginwindow', 'plist com.unixnu.piano-osk-watch-loginwindow',
                                         'pref com.unixnu.piano-osk-watch-loginwindow'], 'owner preference startup-disabled'),
    )

    def function(self, *names):
        source = (HERE / 'install.sh').read_text()
        return '\n'.join(re.search(rf'^{name}\(\) {{.*?^}}$', source, re.M | re.S)[0] for name in names)

    def test_the_truth_table_of_on_and_off(self):
        script = self.function('startup_evaluate') + '\nstartup_evaluate old\n'
        self.assertEqual(len({row[0] for row in self.TRUTH}), len(self.TRUTH))
        for row, task, facts, why in self.TRUTH:
            with self.subTest(row=row):
                label = 'com.unixnu.piano-' + task
                scope = 'loginwindow' if task.endswith('-loginwindow') else 'aqua' if task in ('rotated', 'osk-watch-aqua') else 'system'
                domain = {'system': 'system', 'aqua': 'user/501', 'loginwindow': 'login-window'}[scope]
                r = subprocess.run(['/bin/sh', '-c', script], input='\n'.join(['uid 501', f'task {label} {scope} 1', *facts]) + '\n',
                                   capture_output=True, text=True, timeout=10)
                self.assertEqual((r.returncode, r.stderr), (0, ''))
                self.assertEqual(r.stdout, f'{domain}\t{label}\t{"off" if why else "on"}\t{why or "-"}\n')

    def test_a_rollback_keeps_a_view_job_only_for_a_switched_off_record(self):
        labels = {'system': 'com.unixnu.piano-wifi-join', 'user/501': 'com.unixnu.piano-osk-watch-aqua', 'login-window': OSK_LOGIN}
        root, tab = self.tmp / 'kept-root', '\t'
        for d in VIEW_DIRS:
            (root / d.lstrip('/')).mkdir(parents=True)
        choices = [*labels.items(), ('system', 'com.unixnu.piano-keepawake'), ('user/501', ROTATED)]
        for domain, label in choices:
            (root / (VIEW_DAEMONS if domain == 'system' else VIEW_AGENTS).lstrip('/') / (label + '.plist')).write_text('')
        (root / 'choices').write_text(''.join(f'{d}{tab}{l}{tab}on{tab}-\n' for d, l in choices))
        (root / 'manifest.tsv').write_text(''.join(f'u{tab * 8}/Library/LaunchDaemons/{l}.plist\n' for l in (labels['system'], OSK_LOGIN)))
        supervisors = [(-2, 'com.unixnu.piano-system-support', 'daemon'), (501, SESSION_SUPERVISOR, 'loose-agent')]
        rows = [(-2, labels['system'], 'daemon'), (501, OSK, 'bundled-agent'), (248, OSK_LOGIN, 'loose-agent'), *supervisors]
        script = (f'R="{root}"; S=$R; CHOICES=$R/choices; VIEW_DAEMONS={VIEW_DAEMONS}; VIEW_AGENTS={VIEW_AGENTS}\n'
                  'old_switches() { cat "$R/records"; }\n' + self.function('view_on_disk', 'choices_kept')
                  + f'\nchoices_kept "$(printf "%s\\n" com.unixnu.piano-keepawake {ROTATED})"\n')
        for state, expected in (('blocked unregistered', []), ('enabled allowed', []), ('blocked switched-off', [
                f'view {VIEW_DAEMONS}/com.unixnu.piano-wifi-join.plist', f'view {VIEW_AGENTS}/{OSK_VIEW}.plist', f'agent 501 {OSK}.plist',
                f'view {VIEW_AGENTS}/{OSK_LOGIN}.plist', f'view {VIEW_DAEMONS}/com.unixnu.piano-keepawake.plist',
                'list com.unixnu.piano-keepawake', f'view {VIEW_AGENTS}/{ROTATED}.plist', f'list {ROTATED}'])):
            with self.subTest(state=state):
                (root / 'records').write_text(''.join(f'{u} {l} {kind} {state}\n' for u, l, kind in rows))
                r = subprocess.run(['/bin/sh', '-c', script], capture_output=True, text=True, timeout=20)
                self.assertEqual((r.returncode, r.stderr), (0, ''))
                self.assertEqual(r.stdout.splitlines(), expected)

    def test_a_login_items_record_names_who_switched_it_off(self):
        rows = [(501, OSK, 'bundled', state) for state in (True, False, 'unregistered')]
        (self.tmp / 'dump').write_text(self.btm_dump(rows))
        r = subprocess.run(['/bin/sh', '-c', f'sfltool() {{ cat "{self.tmp}/dump"; }}\n' + self.function('startup_btm') + '\nstartup_btm'],
                           capture_output=True, text=True, timeout=10)
        self.assertEqual([line.split()[3:] for line in r.stdout.splitlines()],
                         [['enabled', 'allowed'], ['blocked', 'switched-off'], ['blocked', 'unregistered']])

    def test_a_barrier_flushes_the_whole_volume(self):
        # F_FULLFSYNC covers one file; launchd's override file and the new plists are others (fcntl(2)).
        text = self.function('sync_barrier')
        state = self.tmp / 'barrier'
        state.mkdir()
        run = lambda path: subprocess.run(['/bin/sh', '-c', f'NOCHOWN=0 STATE="{path}"\n{text}\nsync_barrier'], capture_output=True, text=True, timeout=60)
        r = run(state)
        self.assertEqual((r.returncode, r.stderr), (0, ''))
        self.assertIn('0x80044101', text)   # FSIOC_SYNC_VOLUME, bsd/sys/fsctl.h
        self.assertNotEqual(run(state / 'absent').returncode, 0)

    def test_an_enable_that_is_not_on_disk_yet_is_awaited_or_refused(self):
        rig, installer = self.installed_92k('enable')
        launchd, everything = rig.tmp / 'launchd', self.everything()
        start = self.tmp / 'enable-start'
        launchctl = lambda *a: subprocess.run([rig.tmp / 'bin/launchctl', *a], env=rig.env, check=True, timeout=20)
        services = ('system/com.unixnu.piano-wifi-join', 'system/com.unixnu.piano-lw-quiet', f'user/501/{OSK}')
        jobs = lambda: {p: p.read_bytes() for d in (*LIBRARY_DIRS, *VIEW_DIRS) for p in rig.root(d).glob('*')}
        for direction, tree in (('upgrade', self.new_stage), ('rollback', self.old_stage)):
            for service in services if direction == 'upgrade' else services[:2]:
                launchctl('disable', service)
            self.snapshot(rig, start)
            for delay in ('never', '3'):
                with self.subTest(direction=direction, delay=delay):
                    self.restore(rig, start)
                    stage.sync_tree(rig.tmp / 'stage', tree)
                    (launchd / 'override-delay').write_text(delay)
                    for service in services:
                        launchctl('enable', service)   # launchd answers "enabled"; its file still says disabled
                    before = jobs()
                    if delay == 'never':
                        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT)
                        self.assertEqual(rc, 1, log)
                        self.assertIn('launchd did not record the startup choices on disk', log)
                        self.assertEqual(jobs(), before)
                        self.assertFalse(rig.root(STATE + '/startup-handover').exists())
                    else:
                        self.apply(rig, installer, tree, direction, everything)
                        steps = self.apply_cuts(rig, installer, start, tree, direction, services, delay)
                        journal = next(i for i, step in enumerate(steps, 1) if step.endswith('/startup-handover'))
                        for index in range(journal, len(steps) + 1):
                            snapshot = rig.tmp / f'{direction}-cuts' / str(index)
                            self.assertEqual(self.tasks_on(snapshot / 'root', snapshot / 'launchd'), everything, steps[index - 1])
                        (launchd / 'override-delay').unlink()
            self.boot(rig)

    def apply_cuts(self, rig, installer, start, tree, direction, services, delay):
        """The same run again with a snapshot at every cut; the cuts before the journal still have the old file state."""
        self.restore(rig, start)
        (rig.tmp / 'launchd/override-delay').write_text(delay)
        folder = rig.tmp / f'{direction}-cuts'
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir()
        for service in services:
            subprocess.run([rig.tmp / 'bin/launchctl', 'enable', service], env=rig.env, check=True, timeout=20)
        rig.env['CUTS'] = str(folder)
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT, umask=0o077)
        del rig.env['CUTS']
        self.assertEqual(rc, 0, log)
        return (folder / 'steps').read_text().splitlines()

    def test_a_switched_off_record_outranks_a_pending_request(self):
        self.record_and_request('blocked', 'pending', True)

    def test_a_switched_off_record_needs_no_request(self):
        self.record_and_request('blocked', None, True)

    def test_an_unregistered_agent_with_a_pending_request_is_on(self):
        self.record_and_request('unregistered', 'pending', False)

    def record_and_request(self, record, profile, off):
        rig, installer = self.installed_92k('request')
        launchd, state = rig.tmp / 'launchd', rig.root(LOGIN_STATE)
        (launchd / 'btm').write_text(self.btm_92k(registered=() if record == 'unregistered' else tuple(AQUA), **{record: tuple(AQUA)}))
        (launchd / 'btm-blocked').write_text('\n'.join(AQUA) + '\n' if record == 'blocked' else '')
        (launchd / 'btm-registered').write_text('')
        if profile:
            (state / 'done/501').replace(state / 'pending/501')
        else:
            (state / 'done/501').unlink()
        expected = self.everything() - (set(AQUA.values()) if off else set())
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected if profile else self.everything() - set(AQUA.values()))
        self.apply(rig, installer, self.new_stage, 'upgrade', expected, cuts=True)

    def test_a_job_switched_on_in_the_view_survives_a_rollback_its_own_record_blocks(self):
        self.kept_after_rollback((*AQUA, 'com.unixnu.piano-wifi-join', OSK_LOGIN),
                                 lambda session, system: {*AQUA.values(), 'com.unixnu.piano-wifi-join', OSK_LOGIN})

    def test_tasks_switched_on_in_the_view_survive_a_rollback_their_supervisors_records_block(self):
        self.kept_after_rollback(tuple(Path(p).stem for p in SUPERVISOR_PLISTS.values()),
                                 lambda session, system: session | system | {'com.unixnu.piano-rotated-loginwindow'})

    def kept_after_rollback(self, blocked, stopped):
        rig, installer = self.installed_92k('blocked')
        launchd, everything = rig.tmp / 'launchd', self.everything()
        session = {label for label, row in self.tasks.items() if row[0] == 'aqua'} - {'com.unixnu.piano-aerial-idle-still'}
        system = {label for label, row in self.tasks.items() if row[0] == 'system'}
        login = 'com.unixnu.piano-rotated-loginwindow'
        launchctl = lambda *a: subprocess.run([rig.tmp / 'bin/launchctl', *a], env=rig.env, check=True, timeout=20)
        off = stopped(session, system)
        (launchd / 'btm').write_text(self.btm_92k(blocked=blocked))
        (launchd / 'btm-blocked').write_text('\n'.join(blocked) + '\n')
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), everything - off)
        self.apply(rig, installer, self.new_stage, 'upgrade', everything - off)
        self.boot(rig)
        # Everything on again, but one: the owner's present choice. The old records stay switched off.
        for label in off - {OSK_LOGIN, login}:
            if label in AQUA.values() or label in session:
                launchctl('enable', f'user/501/{label}')
            else:
                launchctl('enable', f'system/{label}')
        listed = rig.root(PREF_OFF)
        listed.write_text(''.join(line for line in listed.read_text().splitlines(True) if line.strip() not in (OSK_LOGIN, login)))
        launchctl('disable', f'user/501/{ROTATED}')
        expected = everything - {ROTATED}
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        self.apply(rig, installer, self.old_stage, 'rollback', expected, cuts=True)
        self.boot(rig)
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        # Turned on in Login Items later, the old runner does not run beside the kept one; a new account has one runner too.
        (launchd / 'btm-blocked').write_text('')
        (launchd / 'btm').write_text(self.btm_92k())
        (launchd / 'btm-registered').write_text('\n'.join(AQUA) + '\n')
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        self.assertEqual(self.tasks_on(rig.root('/'), launchd, 503), everything)
        self.apply(rig, installer, self.new_stage, 'upgrade', expected, cuts=True)
        self.assertFalse(rig.root(KEPT).exists())
        self.boot(rig)
        self.apply(rig, installer, self.old_stage, 'rollback', expected)   # nothing blocks the old runners now: none is kept
        self.assertFalse([p for d in VIEW_DIRS for p in rig.root(d).glob('*')])

    def test_owner_lists_with_crlf_lines(self):
        rig, installer = self.installed_92k('crlf')
        launchd = rig.tmp / 'launchd'
        login = 'com.unixnu.piano-rotated-loginwindow'
        listed = f'com.unixnu.piano-keepawake\r\n{login}\r\n'.encode()
        migrated = f'gui/501 {ROTATED} disabled\r\n'.encode()
        fixtures.write(rig.root(PREF_OFF), listed)
        fixtures.write(rig.root(PREF_MIGRATED), migrated)
        expected = self.everything() - {'com.unixnu.piano-keepawake', login, ROTATED}
        self.assertEqual(self.tasks_on(rig.root('/'), launchd), expected)
        self.apply(rig, installer, self.new_stage, 'upgrade', expected, cuts=True)
        self.boot(rig)
        self.apply(rig, installer, self.old_stage, 'rollback', expected, cuts=True)
        self.assertEqual((rig.root(PREF_OFF).read_bytes(), rig.root(PREF_MIGRATED).read_bytes()), (listed, migrated))

    def test_the_login_window_jobs_obey_their_list(self):
        for label in (OSK_LOGIN, 'com.unixnu.piano-rotated-loginwindow'):
            argv = self.view_jobs()[label][2]['ProgramArguments']
            self.assertEqual(argv[:2], ['/bin/sh', '-c'])
            listed = self.tmp / (label + '.list')
            run = [*argv[:2], argv[2].replace(PREF_OFF, str(listed)), argv[3], '/bin/echo', 'a  b', 'ran']
            for text, expected in ((None, 'a  b ran\n'), (label + '-other\n', 'a  b ran\n'), (f'x\n{label}\n', ''), (f'x\r\n{label}\r\n', ''),
                                   (f'x\n{label}', '')):
                with self.subTest(job=label, listed=text):
                    listed.unlink(missing_ok=True)
                    if text is not None:
                        listed.write_bytes(text.encode())
                    r = subprocess.run(run, capture_output=True, text=True, timeout=10)
                    self.assertEqual((r.returncode, r.stdout, r.stderr), (0, expected, ''))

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
            ('kept-here', None, None, True), ('kept-elsewhere', None, None, False), ('kept-in-the-view', None, None, True),
            ('kept-here-upgrade', 'upgrade', ('done', 'com.unixnu.piano-osk-watch.plist\nmain\n'), True),
            ('kept-here-rollback', 'rollback', ('pending', 'com.unixnu.piano-osk-watch.plist\nmain\n'), True),
            ('kept-elsewhere-rollback', 'rollback', ('pending', 'com.unixnu.piano-osk-watch.plist\nmain\n'), False),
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
                if name.startswith('kept'):
                    uid = 499 if 'elsewhere' in name else os.getuid()
                    (state / 'startup-kept').write_text(f'view /x\nagent {uid} com.unixnu.piano-osk-watch.plist\n')
                    if name != 'kept-in-the-view':
                        fixtures.write(root / BINARY.lstrip('/'), b'')
                fixtures.write(root / AQUA_HELPER.lstrip('/'), script.read_bytes())
                self.assertEqual(self.aqua_view_active(root, OSK, os.getuid()), expected)   # the model's twin agrees
                target = root / 'target.sh'
                target.write_text('#!/bin/sh\nprintf ran >> "$PIANO_WRAPPER_LOG"\n')
                target.chmod(0o755)
                log = root / 'ran'
                result = subprocess.run(['/bin/sh', str(script), 'com.unixnu.piano-osk-watch.plist', str(target)],
                                        env={**os.environ, 'PIANO_USERLAND_ROOT': str(root), 'PIANO_WRAPPER_LOG': str(log)},
                                        capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(log.exists(), expected)

    def load_view_jobs(self, rig, off=()):
        loaded = {'gui/0', 'gui/501', 'system/com.unixnu.pianousb-shell', f'system/{BLUETOOTH}'}
        for label, (_unit, dest, job) in self.view_jobs().items():
            scope = job.get('LimitLoadToSessionType')
            domain = 'system' if dest.startswith(VIEW_DAEMONS + '/') else 'gui/0' if scope == 'LoginWindow' else 'gui/501'
            if label not in off or scope == 'LoginWindow':   # a LoginWindow job loads, finds its line and exits
                loaded.add(f'{domain}/{label}')
        (rig.tmp / 'launchd/loaded').write_text('\n'.join(sorted(loaded)) + '\n')
        return loaded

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
        rc, log = rig.run('--live', installer, timeout=RUN_LIMIT)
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
        rc, live_log = rig.run('--live', installer, timeout=RUN_LIMIT)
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
                # Login Items clears "allowed" (REA-btm-login-items-rows-1224 row 15); unregistering clears "enabled".
                disposition = {True: 'enabled, allowed, notified', False: 'enabled, disallowed, notified',
                               'unregistered': 'disabled, allowed, notified'}[allowed]
                url = (f'file:///Applications/PianoMonitor.app/Contents/Library/LaunchAgents/{label}.plist'
                       if kind == 'bundled' else f'file:///Library/LaunchDaemons/{label}.plist')
                dump.extend((f' #{index}:', f'    Type: {item_type} (0x{int(value):02x})',
                             f'    Identifier: {value}.{label}', f'    URL: {url}',
                             f'    Disposition: [{disposition}] (0x0)'))
        return '\n'.join(dump) + '\n'


if __name__ == '__main__':
    unittest.main(verbosity=2)
