#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run in the composed tree. Only a scratch Data root, simulated launchd and host IOKit fixture are used."""
import importlib.util
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
POLICY = ROOT / 'package/PianoPolicy'
MAIN = 'com.apple.PerfPowerServices'
EXT = MAIN + 'Extended'
DESK = ['com.apple.watchdogd', 'com.apple.mobileactivationd', 'com.apple.security.xprotectd']
UNIT = 'piano-battery-history'
DEST = '/usr/local/libexec/' + UNIT
spec = importlib.util.spec_from_file_location('fixtures', HERE.parent / 'test-stage.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)
stage = fixtures.stage

# Only these stub commands exist in the task's PATH. A load of the main
# service delivers synthetic samples through the real host-linked SMC client.
LAUNCHCTL = r'''#!/bin/sh
set -eu
cd "$L"
printf '%s\n' "$*" >> calls
case "$1 $2" in
    'print-disabled system')
        [ ! -e unreadable ] || exit 1
        printf 'disabled services = {\n'
        awk '{printf "\t\"%s\" => %s\n",$1,$2}' overrides
        [ -e truncated ] || echo '}'
        ;;
    'enable system/'*)
        label=${2#system/}
        [ ! -f "fail-$label" ] || exit 1
        [ ! -f ignore ] || exit 0
        awk -v l="$label" '$1!=l; END {print l, "enabled"}' overrides > new
        mv new overrides ;;
    'print system/'*) [ -f "loaded-${2#system/}" ] ;;
    'bootstrap system')
        [ -f "$3" ] && [ ! -f fail-load ] || exit 1
        label=${3##*/}
        label=${label%.plist}
        grep -qxF "$label enabled" overrides
        : > "loaded-$label"
        if [ "$label" = com.apple.PerfPowerServices ]; then "$CLIENT" > history; fi ;;
    *) exit 64 ;;
esac
'''


def build_client(tmp):
    # Use the same stand-ins as test_smc_client.py. Record the class
    # property instead of discarding string properties in the fixture.
    fixture = (POLICY / 'tests/smc_client_fixture.cpp.in').read_text().split('int main()')[0]
    fixture = fixture.replace('bool setProperty(const char *, const char *) { return true; }', '''
      std::string clientClass;
      bool setProperty(const char *key, const char *value) {
        if (!strcmp(key, "IOUserClientClass")) clientClass = value;
        return true;
      }''')
    body = re.sub(r'^#include .*$', '', (POLICY / 'AppleSmc.cpp').read_text(), flags=re.M)
    source = tmp / 'client.cpp'
    publisher = (POLICY.parent / 'PianoPower/PianoBattery.cpp').read_text()
    publisher = re.sub(r'^#include .*$', '', publisher, flags=re.M)
    publisher = publisher.replace('&pianopower::batteryReserve()', '&batteryReserve()')   # it lies in battery_host here
    consumer = (HERE / 'history_host.cpp.in').read_text().replace('//@PIANO_BATTERY@', publisher)
    source.write_text(fixture.replace('//@APPLE_SMC@', body) + consumer)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-c', POLICY.parent / 'PianoPower/AcDebounce.c', '-o', tmp / 'ac.o'], check=True)
    subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', POLICY,
                    '-I', POLICY.parent / 'PianoPower', '-I', HERE, source, tmp / 'ac.o', '-o', tmp / 'client'], check=True)


class History(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory(dir=ROOT / 'private')
        cls.addClassCleanup(work.cleanup)
        cls.tmp = Path(work.name)
        build_client(cls.tmp)
        subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-I', HERE.parent / 'startup-jobs',
                        HERE / 'startup_host.c', '-o', cls.tmp / 'startup'], check=True)
        plan = stage.load_manifest(ROOT / 'configs/userland.toml')
        # Keep the shipping entry and avoid every unrelated build or signing action.
        plan['units'] = [unit for unit in plan['units'] if unit['name'] == UNIT]
        cls.built = stage.build_all(plan, cls.tmp)
        cls.tree = stage.staging_tree(plan, cls.built)

    def setUp(self):
        self.base = self.tmp / self._testMethodName
        self.base.mkdir()
        self.root = self.base / 'root'
        self.db = self.root / 'private/var/db/piano-userland/battery-history'

    def test_desk(self):
        recipe = (ROOT / 'tooling/k27/build-desktop-images.sh').read_text()
        for var in ('LOOPS', 'DENY_DESK'):
            with self.subTest(var=var):
                line = next(s for s in recipe.splitlines() if s.startswith(var + '='))
                self.assertNotIn('PerfPowerServices', line)
                self.assertIn('watchdogd', line)

    def test_seed(self):
        path = self.root / 'private/var/db/com.apple.xpc.launchd/disabled.plist'
        path.parent.mkdir(parents=True)
        for fmt in (plistlib.FMT_XML, plistlib.FMT_BINARY):
            with self.subTest(fmt=fmt):
                keep = {'other': True, MAIN + 'X': True, 'choice': False}
                path.write_bytes(plistlib.dumps(dict(keep, **{MAIN: True, EXT: True}), fmt=fmt))
                old = path.stat()
                stage.seed_early_files(self.root, 'stage', self.built)
                self.assertEqual(plistlib.loads(path.read_bytes()), keep)
                self.assertEqual(path.read_bytes().startswith(b'bplist'), fmt == plistlib.FMT_BINARY)
                self.assertEqual(path.stat().st_ino, old.st_ino)
                path.write_bytes(plistlib.dumps(dict(keep, **{EXT: False}), fmt=fmt))
                old = path.stat()
                stage.seed_early_files(self.root, 'stage', self.built)
                self.assertEqual(path.stat().st_mtime_ns, old.st_mtime_ns)

    def test_client(self):
        result = subprocess.run([self.tmp / 'client'], text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.splitlines(), ['36 64 -900', '37 63 -900'])

    def install(self, disabled, enabled=()):
        rig = fixtures.Rig(self.base, '/bin/sh')
        stage.sync_tree(self.base / 'stage', self.tree)
        if self.built:
            rc, log = rig.run('--boot')
            self.assertEqual(rc, 0, log)
            self.assertEqual(rig.root(DEST).read_bytes(), self.built[0][1])
            self.assertTrue(self.built[0][0]['on'])
            self.assertEqual(rig.root(DEST).stat().st_mode & 0o777, 0o755)
            # Root only the two absolute paths in the scratch copy.
            text = rig.root(DEST).read_text()
            self.assertIn('db=/private/var/db/', text)
            self.assertIn('jobs=/System/Library/', text)
            text = text.replace('db=/private/', 'db="$ROOT"/private/').replace('jobs=/System/', 'jobs="$ROOT"/System/')
            fixtures.write(self.base / 'task', text, 0o755)
        self.jobs = self.root / 'System/Library/LaunchDaemons'
        self.jobs.mkdir(parents=True)
        for label in (MAIN, EXT):
            (self.jobs / (label + '.plist')).touch()
        commands = self.base / 'bin'
        fixtures.write(commands / 'launchctl', LAUNCHCTL, 0o755)
        for cmd in ('/bin/mkdir', '/bin/mv', '/bin/rm', '/usr/bin/awk', '/usr/bin/grep'):
            (commands / Path(cmd).name).symlink_to(cmd)
        self.env = dict(PATH=str(commands), ROOT=str(self.root), L=str(self.base), CLIENT=str(self.tmp / 'client'))
        self.overrides = self.base / 'overrides'
        self.overrides.write_text(''.join(f'{label} disabled\n' for label in disabled) +
                                  ''.join(f'{label} false\n' for label in enabled))

    def launch(self, success=True):
        calls = self.base / 'calls'
        calls.write_text('')
        run = subprocess.run([self.tmp / 'startup', self.base / 'task'], env=self.env, text=True, capture_output=True)
        self.assertEqual(run.returncode == 0, success, run.stdout + run.stderr)
        return calls.read_text().splitlines()

    def test_old_desktop(self):
        self.install([MAIN, *DESK, 'other'], [EXT])
        calls = self.launch()
        self.assertEqual((self.db / 'restored').read_text().splitlines(), [MAIN])
        self.assertEqual(self.overrides.read_text().splitlines(), [*(f'{l} disabled' for l in DESK),
                         'other disabled', f'{EXT} false', f'{MAIN} enabled'])
        self.assertEqual([s for s in calls if s.startswith('enable')], ['enable system/' + MAIN])
        self.assertEqual((self.base / 'history').read_text().splitlines(), ['36 64 -900', '37 63 -900'])

    def test_pair_and_owner(self):
        self.install([MAIN, EXT])
        self.overrides.write_text(f'{MAIN} true\n{EXT} disabled\n')
        (self.base / ('loaded-' + EXT)).touch()
        calls = self.launch()
        self.assertEqual([s for s in calls if s.startswith('bootstrap')], [f'bootstrap system {self.jobs}/{MAIN}.plist'])
        self.assertEqual((self.db / 'restored').read_text().splitlines(), [MAIN, EXT])
        self.overrides.write_text(f'{MAIN} disabled\n{EXT} disabled\n')
        self.assertEqual(self.launch(), [])
        self.assertNotIn('enabled', self.overrides.read_text())

    def test_isolated_choice(self):
        self.install([MAIN, EXT + 'Extra'])
        self.assertEqual(self.launch(), ['print-disabled system'])
        self.assertEqual((self.db / 'restored').read_bytes(), b'')
        self.assertEqual(self.launch(), [])

    def test_no_override(self):
        self.install([])
        self.assertEqual(self.launch(), ['print-disabled system'])
        self.assertEqual(self.launch(), [])

    def test_failed_snapshot(self):
        self.install([MAIN, EXT])
        for error in ('unreadable', 'truncated'):
            file = self.base / error
            file.touch()
            self.assertEqual(self.launch(False), ['print-disabled system'])
            self.assertFalse(self.db.exists())
            file.unlink()
        self.launch()

    def test_enable_readback(self):
        self.install([MAIN, EXT])
        (self.base / 'ignore').touch()
        self.assertIn('enable system/' + MAIN, self.launch(False))
        self.assertFalse((self.db / 'restored').exists())
        self.assertFalse((self.base / 'history').exists())

    def test_first_enable_error(self):
        self.install([MAIN, EXT])
        (self.base / ('fail-' + MAIN)).touch()
        self.launch(False)
        self.assertEqual(self.overrides.read_text().splitlines(), [f'{MAIN} disabled', f'{EXT} enabled'])
        self.assertFalse((self.db / 'restored').exists())
        self.assertTrue((self.base / ('loaded-' + EXT)).exists())

    def test_partial(self):
        self.install([MAIN, EXT])
        failure = self.base / ('fail-' + EXT)
        failure.touch()
        self.launch(False)
        self.assertTrue((self.db / 'pending').exists())
        self.overrides.write_text(f'{MAIN} disabled\n{EXT} disabled\n')
        failure.unlink()
        calls = self.launch()
        self.assertEqual([s for s in calls if s.startswith('enable')], ['enable system/' + EXT])
        self.assertIn(f'{MAIN} disabled', self.overrides.read_text())
        self.assertFalse((self.db / 'pending').exists())

    def test_load_error(self):
        self.install([MAIN, EXT])
        (self.base / 'fail-load').touch()
        self.launch(False)
        self.assertEqual(self.overrides.read_text().splitlines(), [f'{MAIN} enabled', f'{EXT} enabled'])
        self.assertEqual(self.launch(), [])  # launchd loads enabled plists on the next boot


if __name__ == '__main__':
    unittest.main(verbosity=2)
