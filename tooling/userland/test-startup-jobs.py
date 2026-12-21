#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check Step 87 startup inventory, native triggers, live manifests and rollback."""
import importlib.util
import json
from pathlib import Path
import plistlib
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
OBSOLETE = {'com.unixnu.piano-coreimage-compat', 'com.unixnu.piano-camera-grab'}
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
FIRST_LOGIN = 'com.unixnu.piano-first-login'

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

        def helper_text(value):
            return f'#!/bin/sh\nprintf "%s\\n" {value} >> "{log}"\n'

        fixtures.write(helper, helper_text('original'), 0o755)
        fixtures.write(other, helper_text('other'), 0o755)
        disabled.write_text('com.unixnu.test.disabled\n')
        source = (SUPPORT / 'PianoSupport.c').read_text()
        source = source.replace('"/Library/Preferences/com.unixnu.piano.startup-disabled"', json.dumps(str(disabled)))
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

        with subprocess.Popen([program, 'aqua']) as proc:
            try:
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

    def new_units(self):
        return [(u['name'], True,
                 [(f['dest'], f['mode'], (ROOT / f['sources'][0]).read_bytes() if f['build'] == 'copy' else b'support')
                  for f in u['files']])
                for u in self.plan['units'] if u['name'] in PROFILES]

    def old_units(self):
        labels = {'com.unixnu.piano-airplay-420',
                  'com.unixnu.piano-rotated-loginwindow', FIRST_LOGIN}
        return [(u['name'], True, [(f['dest'], '0644', base_file(f['source']))])
                for u in self.base['unit'] for f in u.get('file', [])
                if f['dest'].endswith('.plist') and Path(f['dest']).stem in labels]

    def test_upgrade_uninstall_and_rollback(self):
        rig = fixtures.Rig(self.tmp / 'transition', '/bin/sh')
        old_units = self.old_units()
        old = rig.files(old_units)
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
