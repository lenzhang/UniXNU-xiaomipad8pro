#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check Step 87 startup inventory, native triggers, live manifests and rollback."""
import importlib.util
import json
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

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SUPPORT = HERE / 'startup-jobs'
BASE = 'ab55630f639e30e72ffe70c5393790de486f80b9'
CONFIG = 'configs/userland.toml'
OBSOLETE = {'com.unixnu.piano-coreimage-compat', 'com.unixnu.piano-camera-grab', 'com.unixnu.piano-en0-wifi-service'}
# See docs/startup-jobs.md for the purpose and constraints of each exception.
EXCEPTIONS = {'com.unixnu.pianousb-shell', 'com.unixnu.piano-lw-quiet',
              'com.unixnu.piano-power-settings', 'com.unixnu.piano-osk-watch',
              'com.unixnu.piano-osk-watch-loginwindow', 'com.unixnu.piano-wifi-join',
              'com.unixnu.piano-bluetooth-path1', 'com.unixnu.piano-passd-policy'}
PROFILES = {'piano-system-support', 'piano-session-support', 'piano-loginwindow-support'}
SUPERVISORS = {'com.unixnu.' + name for name in PROFILES}
LIST = '/usr/local/libexec/piano-startup-retired.tsv'
BINARY = '/usr/local/libexec/PianoSupport'
STATE = '/private/var/db/piano-userland'
MONITOR = '/Applications/PianoMonitor.app'
MIGRATED = '/Library/Preferences/com.unixnu.piano.startup-migrated'
TRANSITION = '/Library/Preferences/com.unixnu.piano.startup-transition'
FIRST_LOGIN = 'com.unixnu.piano-first-login'

# Record a cut after each exposed handoff operation. Commands in a command
# substitution inherit the installer's PID and share the same cut sequence.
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
    "$R"/Library/Launch*/*.plist|"$R"/Applications/PianoMonitor.app|"$R$STARTUP_BIN"|"$R$STARTUP_LIST"|\
    "$STARTUP_TRANSITION"|"$STARTUP_CHOICES"|"$STARTUP_BACKUP"/paths|"$STARTUP_BACKUP"/*.plist|\
    "$STARTUP_RESTART"|"$STATE/receipt.tsv"|"$STATE/pending.tsv")
      checkpoint "$last" ;;
  esac
}
mv() { command mv "$@" && cut_path "$@"; }
rm() { command rm "$@" && cut_path "$@"; }
launchctl() {
  local code=0
  command launchctl "$@" || code=$?
  case "$1:$code" in bootout:0|bootstrap:0|disable:0|kickstart:0) checkpoint "$*";; esac
  return "$code"
}
'''

spec = importlib.util.spec_from_file_location('stage_fixtures', HERE / 'test-stage.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)


def base_file(path):
    return subprocess.check_output(['git', 'show', f'{BASE}:{path}'], cwd=ROOT, timeout=15)


def launch_definition(dest):
    return stage.dest_kind(dest) in ('daemon', 'agent') or bool(stage.BUNDLED_AGENT.fullmatch(dest))


def compile_program(src, dest):
    subprocess.run(['xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2', str(src), '-o', str(dest)],
                   check=True, timeout=60)


class StartupJobs(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix='piano-startup-tests-')
        cls.addClassCleanup(temp.cleanup)
        cls.tmp = Path(temp.name).resolve()
        cls.scheduler = cls.tmp / 'scheduler'
        compile_program(SUPPORT / 'test-scheduler.c', cls.scheduler)
        binary = cls.tmp / 'PianoSupport'
        compile_program(SUPPORT / 'PianoSupport.c', binary)
        cls.binary = binary.read_bytes()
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
''' + f'#include "{SUPPORT / "PianoSupport.c"}"\n' + '''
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
        cls.plan = stage.load_manifest(ROOT / CONFIG)

    def inventory(self):
        output = subprocess.check_output([self.scheduler, 'inventory'], text=True, timeout=5)
        rows = {}
        for line in output.splitlines():
            scope, label, flags, throttle, interval, path, env, out, err, *argv = line.split('\t')
            self.assertNotIn(label, rows)
            rows[label] = (scope, int(flags), int(throttle), int(interval), path, env, out, err, argv)
        return rows

    def test_every_old_and_current_kit_job(self):
        old = {}
        scripts = {}
        for unit in self.base['unit']:
            for f in unit.get('file', []):
                if launch_definition(f['dest']):
                    job = plistlib.loads(base_file(f['source']))
                    old[job['Label']] = job
                elif f.get('source') and f.get('build') == 'copy' and f['mode'] == '0755':
                    scripts[f['dest']] = base_file(f['source']).split(b'\n', 1)[0]
        bt = plistlib.loads(base_file('tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist'))
        old[bt['Label']] = bt

        tasks = self.inventory()
        self.assertEqual(set(old), set(tasks) | OBSOLETE | EXCEPTIONS)
        self.assertFalse(set(tasks) & (OBSOLETE | EXCEPTIONS))
        for label, row in tasks.items():
            with self.subTest(task=label):
                job = old[label]
                stage.name_script(job, scripts)
                scope = {None: 'system', 'Aqua': 'aqua', 'LoginWindow': 'loginwindow'}[job.get('LimitLoadToSessionType')]
                argv = job['ProgramArguments']
                if scope == 'aqua':
                    self.assertEqual(argv[:2], ['PianoMonitor', '--run-agent'])
                    argv = argv[2:]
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
                env = ' '.join(f'{k}={v}' for k, v in job.get('EnvironmentVariables', {}).items())
                self.assertEqual(row, (scope, flags, job.get('ThrottleInterval', 0), job.get('StartInterval', 0),
                                       path, env, job.get('StandardOutPath', ''), job.get('StandardErrorPath', ''), argv))
        listed = [line.split('\t') for line in (SUPPORT / 'retired.tsv').read_text().splitlines() if line and not line.startswith('#')]
        self.assertEqual({name for _, name in listed}, set(tasks) | OBSOLETE)
        self.assertEqual(len(listed), len(tasks) + len(OBSOLETE))
        self.assertTrue(all(scope == tasks[name][0] for scope, name in listed if name in tasks))

        current = {}
        dests = {f['dest'] for unit in self.plan['units'] for f in unit['files']}
        for unit in self.plan['units']:
            for f in unit['files']:
                if launch_definition(f['dest']):
                    job = plistlib.loads((ROOT / f['sources'][0]).read_bytes())
                    self.assertNotIn(job['Label'], current)
                    current[job['Label']] = job
        self.assertEqual(set(current), SUPERVISORS | (EXCEPTIONS - {bt['Label']}))
        self.assertTrue(all(row[-1][0] in dests or row[-1][0].startswith(stage.SYSTEM_PROGRAMS) for row in tasks.values()))
        for label in SUPERVISORS:
            self.assertEqual(current[label]['ProgramArguments'][0], BINARY)

    def test_restart_backoff(self):
        subprocess.run([self.scheduler, 'retry'], check=True, timeout=5)

    def test_interval(self):
        subprocess.run([self.scheduler, 'interval'], check=True, timeout=5)

    def test_path_and_queue_watch(self):
        root = self.tmp / 'watched'
        root.mkdir()
        subprocess.run([self.scheduler, 'paths', root], check=True, timeout=10)

    def test_native_event_loop_and_payload_refresh(self):
        root = self.tmp / 'runtime'
        root.mkdir()
        helper = root / 'helper'
        log = root / 'calls'
        other = root / 'other'
        disabled = root / 'disabled'
        transition = root / 'transition'

        def helper_text(value):
            return f'#!/bin/sh\nprintf "%s\\n" {value} >> "{log}"\n'

        fixtures.write(helper, helper_text('original'), 0o755)
        fixtures.write(other, helper_text('other'), 0o755)
        disabled.write_text('com.unixnu.test.disabled\n')
        source = (SUPPORT / 'PianoSupport.c').read_text()
        source = source.replace('"/Library/Preferences/com.unixnu.piano.startup-disabled"', json.dumps(str(disabled)))
        source = source.replace(f'"{TRANSITION}"', json.dumps(str(transition)))
        source = source.replace(f'"{MIGRATED}"', json.dumps(str(root / 'migrated')))
        mkdir_state = '    if (mkdir(directory, 0700)'
        source = source.replace(mkdir_state,
                                f'    strlcpy(directory, {json.dumps(str(root / "state"))}, sizeof(directory));\n'
                                + mkdir_state)
        fixture = root / 'PianoSupport.c'
        fixture.write_text(source)
        (root / 'tasks.h').write_text(f'''
static const struct Task tasks[] = {{
    {{ .scope = AQUA, .label = "com.unixnu.test.refresh", .flags = AT_LOAD,
       .argv = (const char *const[]){{{json.dumps(str(helper))}, NULL}} }},
    {{ .scope = AQUA, .label = "com.unixnu.test.once", .flags = AT_LOAD,
       .argv = (const char *const[]){{{json.dumps(str(other))}, NULL}} }},
    {{ .scope = AQUA, .label = "com.unixnu.test.disabled", .flags = AT_LOAD,
       .argv = (const char *const[]){{{json.dumps(str(other))}, NULL}} }},
}};
''')
        program = root / 'PianoSupport'
        compile_program(fixture, program)

        def await_lines(count):
            expire = time.monotonic() + 4
            while time.monotonic() < expire:
                if log.exists() and (lines := log.read_text().splitlines()) and len(lines) >= count:
                    return lines
                time.sleep(0.025)
            self.fail(f'expected {count} launches, saw {log.read_text() if log.exists() else ""}')

        transition.write_text(subprocess.check_output(['/usr/sbin/sysctl', '-n', 'kern.bootsessionuuid'], text=True))
        with subprocess.Popen([program, 'aqua']) as proc:
            try:
                time.sleep(0.25)
                self.assertIsNone(proc.poll())
                self.assertFalse(log.exists())
                transition.unlink()
                self.assertCountEqual(await_lines(2), ['original', 'other'])
                fixtures.write(helper.with_suffix('.new'), helper_text('updated'), 0o755).replace(helper)
                proc.send_signal(signal.SIGUSR1)
                self.assertCountEqual(await_lines(3), ['original', 'other', 'updated'])
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=7)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2)
            self.assertEqual(proc.returncode, 0)

    def stage_live(self, out, *, carry=None, trust=None):
        plan = stage.load_manifest(ROOT / CONFIG)
        plan['units'] = [u for u in plan['units'] if u['name'] in
                         PROFILES | {'piano-monitor-app', 'piano-osk', 'piano-first-login', 'piano-passd-policy'}]
        # These are the real supervisor, app seal, OSK definitions and queue
        # worker. The unrelated OSK watcher build has its own host suite.
        osk = next(u for u in plan['units'] if u['name'] == 'piano-osk')
        osk['files'] = [f for f in osk['files'] if f['dest'] not in
                        {'/usr/local/libexec/piano-osk-watch', '/usr/local/libexec/piano-osk-pinyin'}]
        plan['desktop'] = False
        plan['addons'] = []
        if not trust:
            trust = out.with_suffix('.installed')
            trust.write_bytes(fixtures.trust_cache([[b'q' * 20]]))
        args = SimpleNamespace(live=out, installed_trust=trust, carry=carry, carry_unit=[], drop=[],
                               carry_file=[], no_carry=False,
                               trust_rekey_release=bool(carry))
        return stage.stage_live(args, plan)

    def test_live_manifest_and_trust(self):
        output = self.tmp / 'live'
        report = self.stage_live(output)
        rows, files = stage.read_staging(output / 'staging')
        installed = {r[8]: r for r in rows}
        self.assertEqual(installed[BINARY][1:6], ['file', '1', '0755', 'root', 'wheel'])
        self.assertEqual(files[installed[LIST][7]], (SUPPORT / 'retired.tsv').read_bytes())
        source = output / 'staging' / installed[BINARY][7]
        subprocess.run(['codesign', '--verify', '--strict', source], check=True, timeout=20)
        trust = stage.common.trust_hashes((output / 'kernel.macho.trustcache').read_bytes())
        hashes = {str(f['dest']): bytes.fromhex(f['cdhash']) for f in report['files'] if f['cdhash']}
        self.assertEqual(set(hashes), {BINARY, stage.MONITOR})
        self.assertEqual(trust, {b'q' * 20, *hashes.values()})
        self.assertEqual(set(report['trust']['added_cdhashes']), {h.hex() for h in hashes.values()})
        self.assertEqual({r[9] for r in rows if r[1] in ('daemon', 'agent')},
                         SUPERVISORS | {'com.unixnu.piano-osk-watch-loginwindow'})

    def new_units(self, binary=None):
        return [(u['name'], True,
                 [(f['dest'], f['mode'], (ROOT / f['sources'][0]).read_bytes() if f['build'] == 'copy'
                   else (self.binary if binary is None else binary))
                  for f in u['files']])
                for u in self.plan['units'] if u['name'] in PROFILES]

    def old_units(self):
        labels = {'com.unixnu.piano-airplay-420',
                  'com.unixnu.piano-rotated-loginwindow', FIRST_LOGIN}
        return [(u['name'], True, [(f['dest'], '0644', base_file(f['source']))])
                for u in self.base['unit'] for f in u.get('file', [])
                if f['dest'].endswith('.plist') and Path(f['dest']).stem in labels]

    def full_legacy_jobs(self):
        return {Path(f['dest']).stem: (u['name'], f['dest'], base_file(f['source']))
                for u in self.base['unit'] for f in u.get('file', []) if launch_definition(f['dest'])}

    def monitor_unit(self, name, jobs):
        app = self.tmp / name / 'PianoMonitor.app'
        fixtures.write(app / 'Contents/MacOS/PianoMonitor', self.binary, 0o755)
        fixtures.write(app / 'Contents/Info.plist', plistlib.dumps({
            'CFBundleIdentifier': 'com.unixnu.piano-monitor', 'CFBundleExecutable': 'PianoMonitor',
            'CFBundlePackageType': 'APPL', 'CFBundleVersion': name,
        }))
        for dest, data in jobs:
            fixtures.write(app / dest.removeprefix(MONITOR + '/'), data)
        subprocess.run(['codesign', '--sign', '-', '--force', app], check=True, timeout=30, capture_output=True)
        return ('piano-monitor-app', True,
                [(MONITOR + '/' + path.relative_to(app).as_posix(), f'{path.stat().st_mode & 0o777:04o}', path.read_bytes())
                 for path in sorted(app.rglob('*')) if path.is_file()])

    def probe_boot(self, root, uid=501):
        output = subprocess.check_output([self.boot_probe, root, str(uid)], text=True, timeout=5)
        return {name: (legacy == '1', disabled == '1')
                for name, legacy, disabled in map(str.split, output.splitlines())}

    def instrument(self, rig, *, btm=False, cuts=False):
        source = (HERE / 'install.sh').read_text()
        source = source.replace('[ -n "$R" ] || dscl', 'dscl')
        fixtures.write(rig.tmp / 'bin/dscl', '#!/bin/sh\nprintf "%s\\n" "owner 501" "other 502"\n', 0o755)
        launchctl = rig.tmp / 'bin/launchctl'
        source_ctl = launchctl.read_text().replace('  print)', '''
  asuser) cat "$L/status.$2" ;;
  disable) printf '%s\\n' "$2" | sed 's|^user/|gui/|' >> "$L/disabled" ;;
  enable) awk -v path="gui/${2#user/}" '$0 != path' "$L/disabled" > "$L/disabled.next"
    mv "$L/disabled.next" "$L/disabled" ;;
  print)''')
        launchctl.write_text(source_ctl)
        if btm:
            source = source.replace('if [ -z "$R" ]; then btm=$(startup_btm)', 'if true; then btm=$(startup_btm)')
            source = source.replace('[ -n "$startup_paths" ] && [ -z "$R" ]; then\n  startup_check_btm',
                                    '[ -n "$startup_paths" ]; then\n  startup_check_btm')
            fixtures.write(rig.tmp / 'bin/sfltool', '#!/bin/sh\ncat "$LAUNCHD/btm"\n', 0o755)
        if cuts:
            source = source.replace("trap '' HUP", "trap '' HUP\n" + CUTPOINTS)
            source = source.replace('sync-volume "$1"; }', 'sync-volume "$1" && checkpoint "sync $1"; }')
            source = source.replace('exchange "$startup_monitor" "$R$MONITOR_APP" || return 1',
                                    'exchange "$startup_monitor" "$R$MONITOR_APP" || return 1\n'
                                    '    checkpoint "exchange $MONITOR_APP"')
        return fixtures.write(rig.tmp / 'instrumented-install.sh', source, 0o755)

    def test_shared_binary_update_restarts_all_active_domains_and_retries(self):
        rig = fixtures.Rig(self.tmp / 'shared-update', '/bin/sh')
        installer = self.instrument(rig)
        (rig.tmp / 'launchd/loaded').write_text('gui/0\ngui/501\ngui/502\n')
        rig.files(self.new_units())
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        targets = {'system/com.unixnu.piano-system-support', 'gui/0/com.unixnu.piano-loginwindow-support',
                   'gui/501/com.unixnu.piano-session-support', 'gui/502/com.unixnu.piano-session-support'}
        self.assertTrue(targets <= rig.loaded())
        # Change only the shared Mach-O and inject one failed restart.
        new_source = rig.tmp / 'updated.c'
        new_source.write_text(f'#include "{SUPPORT / "PianoSupport.c"}"\n'
                              '__attribute__((used)) static const char revision[] = "updated fixture";\n')
        new_binary = rig.tmp / 'PianoSupport'
        compile_program(new_source, new_binary)
        self.assertNotEqual(new_binary.read_bytes(), self.binary)
        rig.files(self.new_units(new_binary.read_bytes()))
        launchctl = rig.tmp / 'bin/launchctl'
        original = launchctl.read_text()
        launchctl.write_text(original.replace('  kickstart) ', '''  kickstart)
    [ "$3" != gui/502/com.unixnu.piano-session-support ] || exit 5
    '''))
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 1, log)
        self.assertTrue(rig.root(STATE + '/startup-restart').exists())
        launchctl.write_text(original)
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        self.assertEqual({call.removeprefix('kickstart -k ') for call in rig.calls if call.startswith('kickstart -k ')},
                         targets)
        self.assertFalse(any(call.startswith('kill SIGUSR1 ') for call in rig.calls))
        self.assertFalse(rig.root(STATE + '/startup-restart').exists())
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        self.assertFalse(any(call.startswith('kickstart ') for call in rig.calls))

    def test_interrupted_upgrade_and_rollback_boot_and_resume_at_each_cut(self):
        jobs = self.full_legacy_jobs()
        tasks = self.inventory()
        old_jobs = {label: jobs[label] for label in set(tasks) | OBSOLETE}
        old_monitor = self.monitor_unit('1', [(path, data) for _, path, data in old_jobs.values()
                                              if path.startswith(MONITOR + '/')])
        new_monitor = self.monitor_unit('2', [])
        policy_helpers = {
            'piano-boot-quiet': [('/usr/local/libexec/piano-boot-quiet.sh', '0755', b'#!/bin/sh\nexit 0\n')],
            'piano-swap-vm': [('/usr/local/libexec/piano-swap-vm', '0755', b'#!/bin/sh\nexit 0\n')],
        }
        old_units = [old_monitor] + [(unit, True, [(path, '0644', data), *policy_helpers.get(unit, [])])
                                     for unit, path, data in sorted(old_jobs.values())
                                     if not path.startswith(MONITOR + '/')]
        new_units = [new_monitor, *self.new_units(), *((unit, True, files) for unit, files in policy_helpers.items())]
        rig = fixtures.Rig(self.tmp / 'cuts', '/bin/sh')
        installer = self.instrument(rig, cuts=True)
        loaded_domains = rig.tmp / 'launchd/loaded'
        loaded_domains.write_text('gui/0\ngui/501\n')
        (rig.tmp / 'launchd/status.501').write_text(''.join(f'{name}.plist status=1\n' for name in tasks))
        old_stage = rig.files(old_units)
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        for label, (scope, *_) in tasks.items():
            if scope == 'aqua':
                with loaded_domains.open('a') as stream:
                    print(f'gui/501/{label}', file=stream)
        new_stage = rig.files(new_units)
        definitions = {'system': '/Library/LaunchDaemons/com.unixnu.piano-system-support.plist',
                       'aqua': '/Library/LaunchAgents/com.unixnu.piano-session-support.plist',
                       'loginwindow': '/Library/LaunchAgents/com.unixnu.piano-loginwindow-support.plist'}

        def check_boot(root, final=None):
            bundle = root / MONITOR.lstrip('/')
            subprocess.run(['codesign', '--verify', '--strict', bundle], check=True, timeout=20, capture_output=True)
            probe = self.probe_boot(root)
            for label, (scope, *_) in tasks.items():
                _, path, _ = jobs[label]
                legacy = (root / path.lstrip('/')).is_file()
                self.assertEqual(probe[label], (legacy, False), label)
                # launchd can see the supervisor only when both the
                # definition and shared executable are present.
                supervisor = ((root / definitions[scope].lstrip('/')).is_file()
                              and (root / BINARY.lstrip('/')).is_file()
                              and not probe[label][0])
                self.assertEqual(legacy + supervisor, 1, label)
                if final is not None:
                    self.assertEqual(legacy, final, label)

        def restore(snapshot):
            for name in ('root', 'launchd'):
                shutil.rmtree(rig.tmp / name)
                shutil.copytree(snapshot / name, rig.tmp / name, symlinks=True)

        counts = {}
        for direction, stage_tree, expect_legacy in (('upgrade', new_stage, False), ('rollback', old_stage, True)):
            with self.subTest(direction=direction):
                start = self.tmp / f'{direction}-start'
                for name in ('root', 'launchd'):
                    shutil.copytree(rig.tmp / name, start / name, symlinks=True)
                cuts = self.tmp / f'{direction}-cuts'
                cuts.mkdir()
                stage.sync_tree(rig.tmp / 'stage', stage_tree)
                rig.env['CUTS'] = str(cuts)
                rc, log = rig.run('--live', installer)
                self.assertEqual(rc, 0, log)
                check_boot(rig.root('/'), expect_legacy)
                result = self.tmp / f'{direction}-result'
                for name in ('root', 'launchd'):
                    shutil.copytree(rig.tmp / name, result / name, symlinks=True)
                steps = (cuts / 'steps').read_text().splitlines()
                counts[direction] = len(steps)
                self.assertIn(f'exchange {MONITOR}', steps)
                self.assertTrue(any(step.startswith('bootout ') for step in steps))
                del rig.env['CUTS']
                # The trace freezes the filesystem and mock launchd state at
                # each publication, journal, stop, restart, and sync boundary.
                for index, step in enumerate(steps, 1):
                    with self.subTest(cut=index, step=step.removeprefix(str(rig.root('/')))):
                        snapshot = cuts / str(index)
                        check_boot(snapshot / 'root')
                        restore(snapshot)
                        rc, log = rig.run('--live', installer)
                        self.assertEqual(rc, 0, log)
                        check_boot(rig.root('/'), expect_legacy)
                # Also kill the actual installer at the app exchange and
                # rerun against the files and launchd state it left behind.
                restore(start)
                killed = self.tmp / f'{direction}-killed'
                killed.mkdir()
                rig.env.update(CUTS=str(killed), CUT_AT=str(steps.index(f'exchange {MONITOR}') + 1))
                rc, log = rig.run('--live', installer)
                self.assertEqual(rc, -signal.SIGKILL, log)
                del rig.env['CUTS'], rig.env['CUT_AT']
                check_boot(rig.root('/'))
                rc, log = rig.run('--live', installer)
                self.assertEqual(rc, 0, log)
                check_boot(rig.root('/'), expect_legacy)
                restore(result)
        print(f'startup interruption cuts: {counts["upgrade"]} upgrade + {counts["rollback"]} rollback, 2 actual SIGKILLs')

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
                disposition = 'enabled, allowed, notified' if allowed else 'enabled, disallowed, notified'
                dump.extend((f' #{index}:', f'    Type: {item_type} (0x{int(value):02x})',
                             f'    Disposition: [{disposition}]', f'    Identifier: {value}.{label}',
                             '    Developer Name: (null)', '    Unknown Future Field: ignored'))
        return '\n'.join(dump) + '\n'

    def test_migrated_disable_and_approval_are_per_domain_and_survive_rollback(self):
        rig = fixtures.Rig(self.tmp / 'choices', '/bin/sh')
        installer = self.instrument(rig, btm=True)
        launchd = rig.tmp / 'launchd'
        (launchd / 'loaded').write_text('gui/0\ngui/501\n')
        (launchd / 'disabled').write_text('system/com.unixnu.piano-battery-saver\n'
                                         'gui/0/com.unixnu.piano-rotated-loginwindow\n')
        camera = 'com.unixnu.piano-camera-default'
        wallpaper = 'com.unixnu.piano-aerial-idle-still'
        slim = 'com.unixnu.piano-slim-session'
        front = 'com.unixnu.piano-login-front'
        original_status = (f'{camera}.plist status=2\n{wallpaper}.plist status=0\n'
                           f'{slim}.plist status=1\n{front}.plist status=2\n')
        (launchd / 'status.501').write_text(original_status)
        (launchd / 'btm').write_text(self.btm_dump([
            (501, camera, 'bundled', False),
            (502, camera, 'bundled', True),
            (502, wallpaper, 'bundled', True),
        ]))
        jobs = self.full_legacy_jobs()
        old_app = self.monitor_unit('3', [(jobs[label][1], jobs[label][2]) for label in (camera, wallpaper, slim, front)])
        new_app = self.monitor_unit('4', [])
        startup_daemons = ('com.unixnu.piano-battery-saver', 'com.unixnu.piano-rotated-loginwindow')
        old_units = [old_app] + [(unit, True, [(dest, '0644', data)]) for unit, dest, data in
                                 (jobs[label] for label in startup_daemons)]
        old_stage = rig.files(old_units)
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        rig.files([new_app, *self.new_units()])
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        policy = rig.root(MIGRATED).read_text().splitlines()
        self.assertIn(f'gui/501 {camera} pending', policy)
        self.assertIn(f'gui/501 {wallpaper} unregistered', policy)
        self.assertIn(f'gui/502 {camera} enabled', policy)
        self.assertIn(f'gui/502 {slim} unregistered', policy)
        expected = set(startup_daemons)
        self.assertEqual({label for label, (legacy, off) in self.probe_boot(rig.root('/'), 501).items() if off},
                         expected | {camera, wallpaper, front})
        self.assertEqual({label for label, (legacy, off) in self.probe_boot(rig.root('/'), 502).items() if off},
                         expected | {slim, front})
        self.assertEqual({label for label, (legacy, off) in self.probe_boot(rig.root('/'), 503).items() if off}, expected)
        # Reapplying the layer must never resample the new app as the old one.
        (launchd / 'status.501').write_text('main status=1\n')
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        self.assertEqual(rig.root(MIGRATED).read_text().splitlines(), policy)
        stage.sync_tree(rig.tmp / 'stage', old_stage)
        (launchd / 'status.501').write_text(original_status)
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        self.assertFalse(rig.root(MIGRATED).exists())
        self.assertEqual(set((launchd / 'disabled').read_text().splitlines()), {
            'system/com.unixnu.piano-battery-saver', 'gui/0/com.unixnu.piano-rotated-loginwindow',
            f'gui/501/{wallpaper}', f'gui/502/{slim}', f'gui/502/{front}',
        })
        self.assertIn(f'disable user/501/{front}', rig.calls)
        self.assertIn(f'enable user/501/{front}', rig.calls)
        self.assertTrue(all(self.probe_boot(rig.root('/'))[label] == (True, False)
                            for label in (*startup_daemons, camera, wallpaper, slim, front)))

    def test_installed_login_items_check_compares_step87_profile_to_real_records(self):
        rig = fixtures.Rig(self.tmp / 'btm-check', '/bin/sh')
        installer = self.instrument(rig, btm=True)
        launchd = rig.tmp / 'launchd'
        (launchd / 'loaded').write_text('gui/0\ngui/501\n')
        (launchd / 'status.501').write_text('main status=1\n')
        old = self.full_legacy_jobs()
        bt = 'com.unixnu.piano-bluetooth-path1'
        old[bt] = (bt, f'/Library/LaunchDaemons/{bt}.plist',
                   base_file(f'tooling/native/piano-bluetooth/{bt}.plist'))
        unit, _, files = self.monitor_unit('5', [(old[label][1], old[label][2]) for label in EXCEPTIONS
                                               if old[label][1].startswith(MONITOR + '/')])
        units = [(unit, False, files), *self.new_units()]
        units += [(unit.removeprefix('com.unixnu.'), True, [(path, '0644', data)])
                  for label, (unit, path, data) in sorted(old.items())
                  if label in EXCEPTIONS and not path.startswith(MONITOR + '/')]
        rig.files(units)
        rc, log = rig.run('--live', installer)
        self.assertEqual(rc, 0, log)
        outside = [(501, 'com.unixnu.pianosnap', 'loose', True), (501, 'com.unixnu.piano-monitor', 'app', True)]
        old_daemons = [(-2, label, 'daemon', True) for label, (_, dest, _) in old.items()
                       if dest.startswith('/Library/LaunchDaemons/')]
        old_agents = [(uid, label, 'loose', True) for label, (_, dest, _) in old.items()
                      if dest.startswith('/Library/LaunchAgents/') for uid in (-2, 501)]
        self.assertEqual(len(old_daemons + old_agents + outside), 34)
        (launchd / 'btm').write_text(self.btm_dump(old_daemons + old_agents + outside))
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 1, log)
        self.assertIn('retired record com.unixnu.piano-airplay-420', log)
        self.assertIn('missing com.unixnu.piano-system-support (daemon)', log)
        new_records = ([row for row in old_daemons + old_agents if row[1] in EXCEPTIONS] + outside
                       + [(-2, 'com.unixnu.piano-system-support', 'daemon', True)]
                       + [(uid, label, 'loose', True) for uid in (-2, 501)
                          for label in sorted(SUPERVISORS - {'com.unixnu.piano-system-support'})])
        self.assertEqual(len(new_records), 14)
        (launchd / 'btm').write_text(self.btm_dump(new_records))
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 0, log)
        # Embedded exceptions are allowed in addition to the captured profile.
        extra = [(501, 'com.unixnu.piano-osk-watch', 'bundled', True),
                 (501, 'com.unixnu.piano-passd-policy', 'bundled', False)]
        (launchd / 'btm').write_text(self.btm_dump(new_records + extra))
        self.assertEqual(rig.run('--check', installer)[0], 0)
        removed = [row for row in new_records if row[1] != 'com.unixnu.piano-monitor']
        (launchd / 'btm').write_text(self.btm_dump(removed + [removed[0]]))
        rc, log = rig.run('--check', installer)
        self.assertEqual(rc, 1, log)
        self.assertIn('duplicate record', log)
        self.assertIn('missing PianoMonitor app in UID 501', log)

    def test_upgrade_uninstall_and_rollback(self):
        rig = fixtures.Rig(self.tmp / 'transition', '/bin/sh')
        old_units = self.old_units()
        old = rig.files(old_units)
        # As launchd does, print each job's definition path.
        launchctl = rig.tmp / 'bin/launchctl'
        ctl = launchctl.read_text().replace('  print) grep -qxF "$2" "$L/loaded" || exit 113 ;;', '''
  print) grep -qxF "$2" "$L/loaded" || exit 113
    if [ -f "$L/paths/$2" ]; then printf '\\tpath = %s\\n' "$(cat "$L/paths/$2")"; fi ;;''')
        ctl = ctl.replace('    echo "$2/$label" >> "$L/loaded" ;;', '''
    mkdir -p "$L/paths/$2"
    printf '%s\\n' "${3#"$PIANO_USERLAND_ROOT"}" > "$L/paths/$2/$label"
    echo "$2/$label" >> "$L/loaded" ;;''')
        launchctl.write_text(ctl)
        loaded_domain = rig.tmp / 'launchd/loaded'
        loaded_domain.write_text('gui/0\n')
        rc, log = rig.run()
        self.assertEqual(rc, 0, log)
        by_label = {Path(dest).stem: dest for _, _, files in old_units for dest, _, _ in files}
        old_loose = 'com.unixnu.piano-rotated'
        loose = '/Library/LaunchAgents/' + old_loose + '.plist'
        loose_data = base_file('package/PianoAuto/daemon/' + old_loose + '.plist')
        fixtures.write(rig.root(loose), loose_data)
        with loaded_domain.open('a') as stream:
            print(f'gui/{rig.uid}/{old_loose}', file=stream)
            print('system/com.unixnu.piano-camera-grab', file=stream)
        old_camera = '/Library/LaunchDaemons/com.unixnu.piano-camera-grab.plist'
        for job, path in ((f'gui/{rig.uid}/{old_loose}', loose), ('system/com.unixnu.piano-camera-grab', old_camera)):
            fixtures.write(rig.tmp / 'launchd/paths' / job, path + '\n')
        fixtures.write(rig.root(old_camera), base_file('tooling/native/piano-camera-grab/' + Path(old_camera).name))

        rig.files(self.new_units())
        rc, log = rig.run('--live')
        self.assertEqual(rc, 0, log)
        first_bootstrap = next(i for i, call in enumerate(rig.calls) if call.startswith('bootstrap '))
        for domain, label in (('system', FIRST_LOGIN), (f'gui/{rig.uid}', old_loose),
                              ('system', 'com.unixnu.piano-camera-grab'),
                              ('gui/0', 'com.unixnu.piano-rotated-loginwindow')):
            self.assertIn(f'bootout {domain}/{label}', rig.calls[:first_bootstrap])
        self.assertFalse(any(rig.root(p).exists() for p in [loose, old_camera, *by_label.values()]))
        self.assertTrue(SUPERVISORS <= {path.split('/')[-1] for path in rig.loaded()})
        rc, log = rig.run('--check')
        self.assertEqual(rc, 0, log)
        rc, log = rig.run('--live')
        self.assertEqual(rc, 0, log)
        self.assertFalse(any(call.startswith('bootout ') for call in rig.calls))

        stage.sync_tree(rig.tmp / 'stage', old)
        rc, log = rig.run('--live')
        self.assertEqual(rc, 0, log)
        self.assertFalse(SUPERVISORS & {path.split('/')[-1] for path in rig.loaded()})
        self.assertTrue({FIRST_LOGIN, old_loose} <= {path.split('/')[-1] for path in rig.loaded()})
        self.assertEqual(rig.root(loose).read_bytes(), loose_data)
        for _, _, files in old_units:
            for dest, _, data in files:
                self.assertEqual(rig.root(dest).read_bytes(), data)

        rig.files(self.new_units())
        self.assertEqual(rig.run('--live')[0], 0)
        rig.files([])
        rc, log = rig.run('--live')
        self.assertEqual(rc, 0, log)
        self.assertFalse(rig.root(BINARY).exists())
        self.assertFalse(rig.root(loose).exists())
        self.assertFalse(SUPERVISORS & {path.split('/')[-1] for path in rig.loaded()})

    def test_fresh_install_has_three_scopes(self):
        rig = fixtures.Rig(self.tmp / 'fresh', '/bin/sh')
        (rig.tmp / 'launchd/loaded').write_text('gui/0\n')
        rig.files(self.new_units())
        rc, log = rig.run('--boot')
        self.assertEqual(rc, 0, log)
        self.assertEqual(rig.loaded() - {'gui/0'},
                         {'system/com.unixnu.piano-system-support', f'gui/{rig.uid}/com.unixnu.piano-session-support',
                          'gui/0/com.unixnu.piano-loginwindow-support'})

    def test_carry_prunes_exact_historical_jobs(self):
        rig = fixtures.Rig(self.tmp / 'carry', '/bin/sh')
        old = '/Library/LaunchAgents/com.unixnu.piano-rotated.plist'
        extra = '/usr/local/libexec/piano-other'
        bundled = stage.AGENT_DIR + 'com.unixnu.piano-slim-session.plist'
        rig.files([
            ('pad-install', True, [(old, '0644', base_file('package/PianoAuto/daemon/com.unixnu.piano-rotated.plist')),
                                   (extra, '0755', b'old addon')]),
            ('piano-slim-session', True, [(bundled, '0644', base_file('tooling/native/piano-monitor-app/LaunchAgents/' +
                                                                   Path(bundled).name))]),
        ])
        args = SimpleNamespace(carry=rig.tmp / 'stage', carry_unit=['pad-install'], carry_dest=[old],
                               drop=[], carry_file=[], no_carry=False)
        files, report = stage.carry_units(args, dict(self.plan, addons=[]), [])
        self.assertEqual({f['dest']: data for f, data in files}, {extra: b'old addon'})
        self.assertEqual(set(report['retired_startup_jobs']), {old, bundled})
        self.assertEqual(report['dropped'], ['piano-slim-session'])

    def test_failed_legacy_bootout_keeps_definitions_and_can_retry(self):
        rig = fixtures.Rig(self.tmp / 'retry-install', '/bin/sh')
        label = 'com.unixnu.piano-airplay-420'
        legacy = f'/Library/LaunchDaemons/{label}.plist'
        data = base_file(f'tooling/userland/{label}.plist')
        rig.files([('piano-airplay-420', True, [(legacy, '0644', data)])])
        self.assertEqual(rig.run('--boot')[0], 0)
        launcher = rig.tmp / 'bin/launchctl'
        original = launcher.read_text()
        launch_error = f'''
if [ "$1" = print ] && [ "$2" = system/{label} ]; then
    echo "launchd query failed" >&2
    exit 5
fi
'''
        launcher.write_text(original.replace('L=$LAUNCHD', launch_error + 'L=$LAUNCHD'))
        rig.files(self.new_units())
        rc, output = rig.run('--live')
        self.assertEqual(rc, 1, output)
        self.assertIn('startup job retirement incomplete', output)
        self.assertEqual(rig.root(legacy).read_bytes(), data)
        for _, _, files in self.new_units():
            for path, _, _ in files:
                if path.endswith('.plist'):
                    self.assertFalse(rig.root(path).exists(), path)
        launcher.write_text(original)
        rc, output = rig.run('--live')
        self.assertEqual(rc, 0, output)
        self.assertFalse(rig.root(legacy).exists())
        self.assertEqual(SUPERVISORS - {'com.unixnu.piano-loginwindow-support'},
                         {name.split('/')[-1] for name in rig.loaded()})


if __name__ == '__main__':
    unittest.main()
