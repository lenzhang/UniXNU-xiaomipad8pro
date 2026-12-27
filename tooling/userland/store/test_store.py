#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests of tooling/userland/store: the registration of installed apps, the launchd trace and the outcome names.

LaunchServices, launchctl and sleep are stand-ins (fixtures/). The apps are made here; a receipt is a surrogate: bytes that say so.
"""
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import unicodedata
import unittest

HERE = Path(__file__).resolve().parent
DATA = '/System/Volumes/Data'
WAITS = [15, 30, 60, 120, 240]


def compile_helper(output, *flags):
    subprocess.run(['nice', '-n', '19', 'xcrun', 'clang', '-arch', 'arm64', '-mmacosx-version-min=14.0', '-O2', '-Wall', '-Wextra',
                    '-Werror', *flags, str(HERE / 'piano-store-apps.c'), '-o', str(output)], check=True)


class Apps(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.build.cleanup)
        cls.program = Path(cls.build.name) / 'piano-store-apps'
        compile_helper(cls.program, '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                       '-I', str(HERE / 'fixtures'), '-framework', 'CoreFoundation')

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(os.path.realpath(temporary.name))
        self.folder = self.root / 'Applications'
        self.ls = self.root / 'ls'
        self.folder.mkdir()
        self.ls.mkdir()

    def app(self, name='Sample.app', identifier='test.sample', receipt=True, program=True, info=True):
        app = self.folder / name
        (app / 'Contents/MacOS').mkdir(parents=True)
        if info:
            (app / 'Contents/Info.plist').write_bytes(
                plistlib.dumps({'CFBundleIdentifier': identifier, 'CFBundleExecutable': 'sample', 'CFBundlePackageType': 'APPL'}))
        if program:
            (app / 'Contents/MacOS/sample').write_bytes(b'surrogate program')
        if receipt:
            (app / 'Contents/_MASReceipt').mkdir()
            (app / 'Contents/_MASReceipt/receipt').write_bytes(b'surrogate receipt, made by test_store.py')
        return app

    def record(self, *rows):
        (self.ls / 'db').write_text(''.join(f'{identifier}\t{path}\n' for identifier, path in rows))

    def run_helper(self, *arguments):
        shutil.rmtree(self.ls / 'calls', ignore_errors=True)
        (self.ls / 'calls').unlink(missing_ok=True)
        run = subprocess.run([str(self.program), *arguments, str(self.folder)], env={**os.environ, 'FAKE_LS': str(self.ls)},
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(run.stderr, '')
        calls = (self.ls / 'calls').read_text().splitlines() if (self.ls / 'calls').exists() else []
        self.sleeps = [int(c.split()[1]) for c in calls if c.startswith('sleep ')]
        self.added = [c.split(' ', 1)[1] for c in calls if c.startswith('register ')]
        self.assertEqual(len(self.sleeps) + len(self.added), len(calls), calls)
        self.line = run.stdout
        self.counts = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', run.stdout)}
        return run.returncode

    def assert_counts(self, **wanted):
        self.assertEqual({k: self.counts[k] for k in wanted}, wanted)

    def test_absent_registration(self):
        app = self.app()
        self.assertEqual(self.run_helper('--check'), 1)
        self.assert_counts(apps=1, store=1, recorded=0, absent=1)
        self.assertEqual((self.sleeps, self.added), ([], []))
        self.assertEqual(self.run_helper(), 0)
        self.assertEqual((self.sleeps, self.added), ([15], [str(app)]))
        self.assert_counts(recorded=1, absent=0)
        self.assertEqual(self.run_helper('--check'), 0)

    def test_record_from_before_the_volumes_were_paired(self):
        # The state of 2026-11-29: the record names the Data path, so nothing is recorded on "/".
        app = self.app()
        self.record(('test.sample', f'{DATA}{app}'))
        self.assertEqual(self.run_helper('--check'), 1)
        self.assert_counts(recorded=0, data_path=1, absent=0)
        self.assertEqual(self.run_helper(), 0)
        self.assertEqual(self.added, [str(app)])
        self.assert_counts(recorded=1, data_path=0)

    def test_a_copy_elsewhere_is_not_this_app(self):
        app = self.app()
        self.record(('test.sample', '/Users/Shared/Sample.app'))
        self.assertEqual(self.run_helper(), 0)
        self.assertEqual(self.added, [str(app)])

    def test_macos_records_it_first(self):
        app = self.app()
        (self.ls / 'on-sleep').write_text(f"printf 'test.sample\\t%s\\n' '{app}' > '{self.ls}/db'\n")
        self.assertEqual(self.run_helper(), 0)
        self.assertEqual((self.sleeps, self.added), ([15], []))

    def test_delayed_agent(self):
        app = self.app()
        self.record(('test.sample', app))
        (self.ls / 'down').write_text('3')
        self.assertEqual(self.run_helper('--check'), 75)
        self.assert_counts(unanswered=1, absent=0)
        self.assertEqual(self.run_helper(), 0)   # two more unanswered lookups, then the record
        self.assertEqual((self.sleeps, self.added), ([15, 30], []))

    def test_an_agent_that_never_answers_ends(self):
        self.app()
        (self.ls / 'down').write_text('1000')
        self.assertEqual(self.run_helper(), 75)
        self.assertEqual((self.sleeps, self.added), (WAITS, []))

    def test_a_refused_registration_is_reported_and_ends(self):
        self.app()
        (self.ls / 'refuse').touch()
        self.assertEqual(self.run_helper(), 1)
        self.assertEqual((self.sleeps, len(self.added)), (WAITS, len(WAITS)))
        self.assert_counts(absent=1, recorded=0)

    def test_interrupted_install(self):
        self.app('No Program.app', 'test.one', program=False)
        self.app('No Info.app', 'test.two', info=False)
        (self.folder / 'Empty.app').mkdir()
        done = self.app('Done.app', 'test.done')
        self.record(('test.done', done))
        before = self.tree()
        self.assertEqual(self.run_helper(), 0)
        self.assert_counts(apps=4, recorded=1, incomplete=3, absent=0)
        self.assertEqual((self.sleeps, self.added), ([], []))
        self.assertEqual(self.tree(), before)
        # The App Store finishes one of them; the next login finds it.
        (self.folder / 'No Program.app/Contents/MacOS/sample').write_bytes(b'surrogate program')
        self.assertEqual(self.run_helper(), 0)
        self.assertEqual(self.added, [str(self.folder / 'No Program.app')])
        self.assert_counts(recorded=2, incomplete=2)

    def test_an_app_without_its_receipt_yet(self):
        app = self.app(receipt=False)
        (app / 'Contents/_MASReceipt').mkdir()
        self.assertEqual(self.run_helper(), 0)
        self.assert_counts(apps=1, store=0, recorded=1)
        (app / 'Contents/_MASReceipt/receipt').touch()
        self.run_helper('--check')
        self.assert_counts(store=0)

    def test_restart(self):
        app = self.app()
        self.assertEqual(self.run_helper(), 0)
        for _ in range(2):
            self.assertEqual(self.run_helper(), 0)
            self.assertEqual((self.sleeps, self.added), ([], []))
        (self.ls / 'db').unlink()   # a Data volume whose database is gone
        self.assertEqual(self.run_helper(), 0)
        self.assertEqual(self.added, [str(app)])

    def test_what_is_left_to_macos(self):
        app = self.app('Real.app', 'test.real')
        self.record(('test.real', app))
        (self.folder / 'Safari.app').symlink_to(app)
        wrapper = self.folder / 'Pad.app'
        (wrapper / 'Wrapper/Pad.app').mkdir(parents=True)
        (wrapper / 'WrappedBundle').symlink_to('Wrapper/Pad.app')
        (self.folder / 'notes.app').write_text('a file')
        (self.folder / '.app').mkdir()
        (self.folder / 'Loading.appdownload').mkdir()
        self.assertEqual(self.run_helper(), 0)
        self.assert_counts(apps=1, recorded=1, incomplete=0)

    def test_names(self):
        for index, name in enumerate(("It's \"50%\" $HOME.app", '微信.app', unicodedata.normalize('NFC', 'Café が.app'))):
            app = self.app(name, f'test.n{index}')
            other = unicodedata.normalize('NFD', str(app))
            with (self.ls / 'db').open('a') as database:
                database.write(f'test.n{index}\t{other}\n')
        self.assertEqual(self.run_helper(), 0)
        self.assert_counts(apps=3, recorded=3)
        self.assertEqual(self.added, [])

    def test_changes_no_file_and_prints_no_name(self):
        self.app('Private Name.app', 'test.unnamed')
        before = self.tree()
        self.assertEqual(self.run_helper(), 0)
        self.assertEqual(self.tree(), before)
        self.assertRegex(self.line, r'^piano-store-apps:( \w+=\d+)+\n$')

    def test_empty_folder_and_arguments(self):
        self.assertEqual(self.run_helper(), 0)
        self.assert_counts(apps=0)
        for arguments, status in ((['--check', 'relative'], 64), (['--other'], 64), (['/a', '/b'], 64), ([str(self.root / 'none')], 66)):
            run = subprocess.run([str(self.program), *arguments], env={**os.environ, 'FAKE_LS': str(self.ls)}, capture_output=True)
            self.assertEqual(run.returncode, status, arguments)

    def test_builds_as_the_kit_builds_it(self):
        compile_helper(Path(self.build.name) / 'kit', '-framework', 'CoreServices')

    def tree(self):
        return sorted((str(p), p.lstat().st_mtime_ns, p.read_bytes() if p.is_file() else b'') for p in self.folder.rglob('*'))


LAUNCHCTL = r'''#!/bin/sh
[ ! -e "$LAUNCHD/silent" ] || exit 1
case "$1" in
  print-disabled) printf 'disabled services = {\n'; sed -n "s|^${2%%/*} \(.*\) \(.*\)|\t\"\1\" => \2|p" "$LAUNCHD/overrides"; echo '}' ;;
  print) case "$2" in
      */com.*) ! grep -qxF "$2" "$LAUNCHD/unloaded" ;;
      esac ;;
  *) echo "$*" >> "$LAUNCHD/changes"; exit 64 ;;
esac
'''


class State(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.launchd = self.root / 'launchd'
        (self.root / 'bin').mkdir()
        self.launchd.mkdir()
        for name in ('overrides', 'unloaded'):
            (self.launchd / name).touch()
        stub = self.root / 'bin/launchctl'
        stub.write_text(LAUNCHCTL)
        stub.chmod(0o755)
        source = (HERE / 'store-state.sh').read_text()
        self.labels = {}
        for name, domain, folder in (('SYSTEM', 'system', 'LaunchDaemons'), ('NAMED_SYSTEM', 'system', 'LaunchDaemons'),
                                     ('AGENTS', 'gui/501', 'LaunchAgents'), ('NAMED_AGENTS', 'gui/501', 'LaunchAgents')):
            entries = re.search(rf"^{name}='([^']*)'", source, re.M)[1].split()
            self.labels[name] = [entry.partition(':')[0] for entry in entries]
            files = self.root / 'System/Library' / folder
            files.mkdir(parents=True, exist_ok=True)
            for entry in entries:
                (files / f"{entry.partition(':')[2] or entry}.plist").touch()

    def run_state(self, *arguments):
        run = subprocess.run(['/bin/sh', str(HERE / 'store-state.sh'), *arguments], capture_output=True, text=True, env={
            'PATH': f"{self.root / 'bin'}:/usr/bin:/bin", 'LAUNCHD': str(self.launchd), 'PIANO_USERLAND_ROOT': str(self.root)})
        self.assertFalse((self.launchd / 'changes').exists())
        self.rows = {tuple(line.split()[1:3]): line.split()[3] for line in run.stdout.splitlines() if line.startswith('job ')}
        return run

    def test_all_on(self):
        run = self.run_state()
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertEqual(set(self.rows.values()), {'on'})
        self.assertEqual(len(self.rows), sum(map(len, self.labels.values())))

    def test_each_state(self):
        (self.launchd / 'overrides').write_text('system com.apple.fairplayd disabled\nsystem com.apple.mobileactivationd true\n'
                                                'gui com.apple.commerce enabled\ngui com.apple.amsengagementd disabled\n')
        (self.launchd / 'unloaded').write_text('system/com.apple.fairplayd\ngui/501/com.apple.amsengagementd\n'
                                               'gui/501/com.apple.appstoreagent\ngui/501/com.apple.storelegacy\n')
        (self.root / 'System/Library/LaunchAgents/com.apple.storelegacy.plist').unlink()
        run = self.run_state()
        self.assertEqual(run.returncode, 1)
        for domain, label, state in (('system', 'fairplayd', 'off'), ('system', 'mobileactivationd', 'held'),
                                     ('gui/501', 'commerce', 'on'), ('gui/501', 'amsengagementd', 'off'),
                                     ('gui/501', 'appstoreagent', 'unloaded'), ('gui/501', 'storelegacy', 'no-file')):
            self.assertEqual(self.rows[domain, f'com.apple.{label}'], state, label)
        self.assertIn('off=2 held=1 unloaded=1 no-file=1\n', run.stdout)

    def test_a_missing_job_file_alone_is_no_fault(self):
        (self.root / 'System/Library/LaunchAgents/com.apple.storelegacy.plist').unlink()
        (self.launchd / 'unloaded').write_text('gui/501/com.apple.storelegacy\n')
        self.assertEqual(self.run_state().returncode, 0)

    def test_launchd_does_not_answer(self):
        (self.launchd / 'silent').touch()
        self.assertEqual(self.run_state().returncode, 75)
        self.assertEqual(self.run_state('me').returncode, 64)

    def test_no_policy_of_ours_turns_off_an_install_job(self):
        # Every com.apple label in the lists of our quiet policy, but the ones it gives back.
        source = (HERE.parent / 'piano-boot-quiet.sh').read_text()
        lists = dict(re.findall(r"^([A-Z0-9_]+)='\n(.*?)'", source, re.M | re.S))
        off = {label for name, text in lists.items() if not re.match('R[0-9]', name) for label in text.split()}
        self.assertIn('com.apple.prngseedd', off)
        self.assertEqual(off & {*self.labels['SYSTEM'], *self.labels['AGENTS']}, set())


class Outcome(unittest.TestCase):
    ORDER = ['launched', 'download_started', 'download_finished', 'on_disk', 'recorded', 'open_offered', 'opened',
             'restart_recorded', 'restart_open_offered', 'restart_opened']

    def outcome(self, data):
        run = subprocess.run([sys.executable, '-I', '-B', str(HERE / 'store_outcome.py')], capture_output=True, text=True,
                             input=data if isinstance(data, str) else json.dumps(data))
        self.assertEqual(run.stderr, '')
        self.assertEqual(run.returncode, 0 if run.stdout.startswith('PASS ') else 1)
        return run.stdout.split()[0]

    def upto(self, step, value=False):
        index = self.ORDER.index(step)
        return {**dict.fromkeys(self.ORDER[:index], True), step: value}

    def test_every_step(self):
        self.assertEqual(self.outcome(dict.fromkeys(self.ORDER, True)), 'PASS')
        names = [self.outcome(self.upto(step)) for step in self.ORDER]
        self.assertEqual(len(set(names)), len(self.ORDER))
        self.assertFalse({'PASS', 'OPEN', 'VOID', 'STOP'} & set(names))
        for step in self.ORDER:
            for value in (None, 1, 'yes'):
                self.assertEqual(self.outcome(self.upto(step, value)), 'OPEN')

    def test_the_three_that_look_alike(self):
        # The page shows Get again in each of them.
        self.assertEqual(self.outcome({**self.upto('download_started'), 'account_prompt': True}), 'ACCOUNT_PROMPT')
        self.assertEqual(self.outcome({**self.upto('download_finished'), 'account_prompt': True}), 'DOWNLOAD_FAILED')
        self.assertEqual(self.outcome(self.upto('recorded')), 'NOT_IN_LAUNCHSERVICES')
        self.assertEqual(self.outcome(self.upto('restart_recorded')), 'LOST_FROM_LAUNCHSERVICES_AFTER_RESTART')

    def test_stop_and_bad_input(self):
        self.assertEqual(self.outcome({**dict.fromkeys(self.ORDER, True), 'challenge': True}), 'STOP')
        for data in ('', '[]', '{', '{"a":' * 100000):
            self.assertEqual(self.outcome(data), 'VOID')
        run = subprocess.run([sys.executable, '-I', '-B', str(HERE / 'store_outcome.py')], capture_output=True, text=True,
                             input='{"private-marker": "private-marker"}')
        self.assertEqual((run.stdout, run.stderr), ('OPEN launched\n', ''))


if __name__ == '__main__':
    unittest.main()
