#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Startup jobs as launchd system jobs in the App-cryptex view (docs/startup-jobs.md).

Checks the inventory against the installed Step 3.6.92k kit (its supervisor's own task table, compiled from the 92k source), the
regression guard (no Piano job under /Library but the USB recovery shell's), the trust of every program, and the installer's
hand-over: upgrade from and rollback to the 92k file list, with a boot model at every cut of both directions."""
from collections import Counter
import importlib.util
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
    "$R/usr/local/libexec/piano-startup-retired.tsv"|"$STATE"/startup-retired/*|"$STATE"/startup-handover|\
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
                self.assertEqual((SCOPES[job.get('LimitLoadToSessionType')], flags, job.get('ThrottleInterval', 0),
                                  job.get('StartInterval', 0), path, env, job.get('StandardOutPath', ''),
                                  job.get('StandardErrorPath', ''), self.direct(job['ProgramArguments'])), row)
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

    # ---- the hand-over --------------------------------------------------------------------------------------------------------

    def instrument(self, rig, *, cuts=False, btm=None):
        source = (HERE / 'install.sh').read_text()
        source = source.replace('[ -n "$R" ] || dscl', 'dscl')
        fixtures.write(rig.tmp / 'bin/dscl', '#!/bin/sh\nprintf "%s\\n" "owner 501" "other 502"\n', 0o755)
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
        new = {}
        for unit in self.plan['units']:
            for f in unit['files']:
                if stage.view_job(f['dest']):
                    new.setdefault(unit['name'], []).append((f['dest'], '0644', (ROOT / f['sources'][0]).read_bytes()))
        new.setdefault('piano-bluetooth-path1', []).append((stage.BT_VIEW_JOB, '0644', bt_data))
        for name, files in helpers.items():
            old.setdefault(name, []).extend(files)
            new.setdefault(name, []).extend(files)
        return ([*shell, *((n, True, f) for n, f in sorted(old.items()))],
                [*shell, *((n, True, f) for n, f in sorted(new.items()))])

    def probe_boot(self, root, uid=501):
        output = subprocess.check_output([self.boot_probe, root, str(uid)], text=True, timeout=5)
        return {name: legacy == '1' for name, legacy, _ in map(str.split, output.splitlines())}

    def runners(self, root):
        """The boot after a cut: launchd's view scan first, then /Library (one job per label and domain), then the 92k
        supervisor, which starts when its plist and program are both there and yields every task whose /Library plist exists."""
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
        return count

    def check_boot(self, root, final=None):
        count = self.runners(root)
        expected = set(self.tasks) | set(EXCEPTIONS) - {'com.unixnu.piano-osk-watch', 'com.unixnu.piano-passd-policy'} | {BLUETOOTH}
        for label in sorted(expected):
            self.assertEqual(count[label], 1, f'{label}: {count[label]} runners')
        self.assertTrue(all(count[label] == 1 for label in NETWORK))
        if final == 'view':
            self.assertFalse([p for d in LIBRARY_DIRS for p in (root / d.lstrip('/')).glob('com.unixnu.piano*')
                              if p.name != Path(USB_SHELL).name])
            self.assertFalse((root / BINARY.lstrip('/')).exists())
        elif final == '92k':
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
        old_stage = rig.files(old_units)
        rc, log = rig.run('--live', installer)   # the installed 92k layout
        self.assertEqual(rc, 0, log)
        self.installed(rig, old_units)
        self.check_boot(rig.root('/'), '92k')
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
                rc, log = rig.run('--live', installer)
                del rig.env['CUTS']
                self.assertEqual(rc, 0, log)
                self.assertIn(f'startup hand-over ({direction}): complete; reboot to start the new layout', log)
                # The running boot is left alone: no job of ours is loaded, unloaded or restarted.
                self.assertFalse([c for c in rig.calls if c.split()[0] in ('bootstrap', 'bootout', 'kickstart', 'kill')
                                  and 'com.unixnu.piano' in c], rig.calls)
                self.installed(rig, units)
                self.check_boot(rig.root('/'), final)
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
                        self.check_boot(snapshot / 'root')
                        if step != 'sync' and index % 5:
                            continue
                        resumed[direction] += 1
                        restore(snapshot)
                        rc, log = rig.run('--live', installer)
                        self.assertEqual(rc, 0, log)
                        self.installed(rig, units)
                        self.check_boot(rig.root('/'), final)
                # Kill the real installer at its first retirement and resume from what it left.
                restore(start)
                killed = self.tmp / f'{direction}-killed'
                killed.mkdir()
                first = next(i for i, step in enumerate(steps, 1) if '/startup-retired/' in step)
                rig.env.update(CUTS=str(killed), CUT_AT=str(first))
                rc, log = rig.run('--live', installer)
                del rig.env['CUTS'], rig.env['CUT_AT']
                self.assertEqual(rc, -signal.SIGKILL, log)
                self.check_boot(rig.root('/'))
                rc, log = rig.run('--live', installer)
                self.assertEqual(rc, 0, log)
                self.check_boot(rig.root('/'), final)
                restore(result)
        # Again forward after the rollback: the earlier retirements stay, under dated names.
        stage.sync_tree(rig.tmp / 'stage', new_stage)
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        self.check_boot(rig.root('/'), 'view')
        retired = rig.root(STATE + '/startup-retired')
        self.assertTrue(list(retired.glob('Library/LaunchDaemons/com.unixnu.piano-system-support.plist.*')))
        print(f'startup hand-over cuts: {counts["upgrade"]} upgrade + {counts["rollback"]} rollback booted, '
              f'{resumed["upgrade"]} + {resumed["rollback"]} resumed, 2 actual SIGKILLs')

    def test_check_reports_a_leftover_definition_and_login_items_records(self):
        _, new_units = self.stages()
        allowed = self.btm_dump([(0, 'com.unixnu.pianousb-shell', 'daemon', True),
                                 (501, 'com.unixnu.piano-monitor', 'app', True),
                                 (501, 'com.unixnu.piano-osk-watch', 'bundled', False)])
        rig = fixtures.Rig(self.tmp / 'check', '/bin/sh')
        installer = self.instrument(rig, btm=allowed)
        rig.files(new_units)
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 0, log)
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
