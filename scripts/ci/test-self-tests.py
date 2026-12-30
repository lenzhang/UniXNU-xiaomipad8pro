#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for the self-test runner's discovery, scheduling, cleanup and duration summary."""
import importlib.util
import io
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch
from xml.etree import ElementTree

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

spec = importlib.util.spec_from_file_location('self_tests', Path(__file__).with_name('self-tests.py'))
self_tests = importlib.util.module_from_spec(spec)
spec.loader.exec_module(self_tests)
self_tests.MAC_FILE = Path(os.devnull)   # these tests make up their own test list
os.environ['PIANO_COMPUTE'] = 'mac'   # and run it here: the build machine would run the repository's own list


class ReleaseTests(unittest.TestCase):
    def test_orphan_visible_once_across_shards(self):
        orphan = 'package/Example/tests/new_host.cpp'
        output = io.StringIO()
        for i in (1, 2):
            with patch.object(self_tests, 'tracked', return_value=[orphan]), \
                 patch.object(self_tests, 'build_line', return_value=None), \
                 patch.object(self_tests, 'load_skips', return_value={}), \
                 patch.object(sys, 'argv', ['self-tests.py', '--list', '--shard', f'{i}/2']), redirect_stdout(output):
                self_tests.main()
        self.assertEqual(output.getvalue().count(orphan), 1)

    def test_nonstandard_main_and_shell_are_audited_without_running_them(self):
        sources = ['firmware/board/test/probe.c', 'tooling/demo/test_case.sh', 'userspace/demo/tests/example.mm']
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in sources:
                (root / name).parent.mkdir(parents=True)
                (root / name).write_text('int main() {}')
            with patch.object(self_tests, 'ROOT', root), patch.object(self_tests, 'tracked', return_value=sources):
                tests, missing = self_tests.collect(None, {sources[0]: 'ARGS: needs OBJ'})
                self.assertEqual(tests, [('member', sources[0], None)])
                self.assertEqual(missing, sources[1:])

    def test_runtime_skips_do_not_count_as_pass(self):
        for line in ('SKIP test_abc firmware missing', 'OK (skipped=1)', '  SKIP: header missing', 'SKIP:'):
            with self.subTest(line=line):
                self.assertTrue(self_tests.runtime_skip(line))

    def test_filtered_list_explains_unavailable_source_once(self):
        local = 'tooling/native/piano-remote/tests/engine_host.c'
        output = io.StringIO()
        for i in (1, 2):
            with patch.object(self_tests, 'tracked', return_value=[local]), \
                 patch.object(self_tests, 'load_skips', return_value={}), \
                 patch.object(sys, 'argv', ['self-tests.py', '--list', '--only', local, '--shard', f'{i}/2']), \
                 redirect_stdout(output):
                self_tests.main()
        self.assertEqual(output.getvalue().count(local), 1)
        self.assertIn('unavailable ' + local, output.getvalue())

    def test_nested_and_empty_runs_are_not_evidence(self):
        for line in ('real package: SKIP (no PACKAGE argument)',
                     'test-uva47: no XNU source provided: the constants check is skipped',
                     '== the session tests skip: no stock GPT bins',
                     '== the rehearsal skips: no stock GPT bins',
                     '== packer bitmap match skips: no packed set',
                     'Ran 0 tests in 0.000s', '2 passed, 1 skipped in 0.1s',
                     'test thing ... skipped "no kit"'):
            with self.subTest(line=line):
                self.assertTrue(self_tests.runtime_skip(line))
        for line in ('1 passed, 0 skipped', 'PASS noise skipped', 'skip_count=3',
                     'fixture: expected 1 once-only skip log', '10 passed, 0 skipped in 1s'):
            self.assertFalse(self_tests.runtime_skip(line), line)

    def test_failed_suite_names_its_failing_case_above_the_last_lines(self):
        checks = ['  ok    check %d' % n for n in range(300)]
        checks[7] = '  FAIL  the plugin stays'
        output = '\n'.join(['part 1', *checks, '', 'FAIL: 1 failure(s)', 'replacing existing signature'])
        shown = self_tests.failure_excerpt(output)
        self.assertEqual(shown[:2], ['line 9: FAIL  the plugin stays', '...'])
        self.assertEqual(shown[2:], output.splitlines()[-25:])
        # A short output is shown as it is, with nothing twice.
        self.assertEqual(self_tests.failure_excerpt('  FAIL  one\nFAIL: 1 failure(s)\n'), ['FAIL  one', 'FAIL: 1 failure(s)'])
        shown = self_tests.failure_excerpt('\n'.join(['FAIL x' + 'y' * 5000] * 90 + ['end'] * 25))
        self.assertEqual((len(shown), shown[40]), (40 + 2 + 25, '... and 50 more failing lines'))
        self.assertLess(max(map(len, shown)), 1100)
        for line in ('FAIL package/x.cpp:181: done', 'ERROR: setUpModule (__main__)', 'a.c:3:1: error: no', 'AssertionError: 1 != 2',
                     'subprocess.TimeoutExpired: no', 'not ok 4'):
            with self.subTest(line=line):
                self.assertTrue(self_tests.FAILING_LINE.search(line))
        for line in ('0 failures', 'ok    a refused error', '31 checks, 0 failures', 'FAILS: none expected'):
            with self.subTest(line=line):
                self.assertFalse(self_tests.FAILING_LINE.search(line))

    def test_public_evidence_omits_child_output(self):
        results = [('a', True, 1, 'real package: SKIP (private location)'),
                   ('b', False, 2, 'private failure details')]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'report.xml'
            self_tests.write_junit(path, results, [], public=True)
            suite = ElementTree.parse(path).getroot()
            self.assertEqual(suite.get('skipped'), '1')
            self.assertEqual(suite.get('failures'), '1')
            self.assertNotIn('private', path.read_text())


class SuiteTests(unittest.TestCase):
    def test_extra_recipes_are_specific_to_their_project_paths(self):
        names = ['tooling/build/test-fetch-enhancement-packs.py', 'package/PianoFastrpc/tests/run-fastrpc-host.sh',
                 'tooling/example/test_cache.sh', 'firmware/bootmenu/test/piano_tools_test.c',
                 'tooling/example/test-new.py']
        with patch.object(self_tests, 'tracked', return_value=names):
            tests, missing = self_tests.collect(None, {})
        self.assertEqual(missing, [names[2]])
        self.assertEqual(tests, [('py', names[0], None), ('sh', names[1], None),
                                 ('native', names[3], None), ('py', names[4], None)])

    def test_generated_header_replaces_only_matching_exclusion(self):
        source = 'package/PianoDpu/tests/dpu_panel_host.cpp'
        skips = {source: 'HEADER: needs PanelTables.h', 'other': 'HEADER: needs PanelTables.h'}
        with patch.object(self_tests, 'load_skips', return_value=skips):
            self.assertEqual(set(self_tests.active_skips()), {'other'})
            skips[source] = 'INPUT: needs local kit'
            self.assertEqual(self_tests.active_skips(), skips)

    def test_panel_fixture_uses_current_generated_header_and_no_build_tree(self):
        path = 'package/PianoDpu/tests/dpu_panel_host.cpp'
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            runner = root / 'scripts/ci/host_inventory.py'
            runner.parent.mkdir(parents=True)
            shutil.copyfile(self_tests.inventory.__file__, runner)
            source = root / path
            source.parent.mkdir(parents=True)
            source.write_text('#include "PanelTables.h"\nint main() {return VALUE != 12;}\n')
            generator = root / 'tooling/panel/panel-tables.py'
            generator.parent.mkdir(parents=True)
            generator.write_text('import pathlib, sys\n'
                                 'pathlib.Path(sys.argv[3]).write_text("#define VALUE " + pathlib.Path(sys.argv[2]).read_text())')
            data = root / 'data/panel'
            data.parent.mkdir()
            with patch.object(self_tests, 'ROOT', root):
                for value, expected in [('12', True), ('13', False)]:
                    data.write_text(value)
                    _, ok, _, log = self_tests.run_one('native', path, None)
                    self.assertEqual(ok, expected, log)
            self.assertFalse((root / 'out').exists())
            self.assertFalse((source.parent / 'PanelTables.h').exists())

    def test_definition_only_module_runs_cases_and_propagates_failure(self):
        name = 'tooling/build/test_content_hash.py'
        with tempfile.TemporaryDirectory() as tmp, patch.object(self_tests, 'ROOT', Path(tmp)), \
                patch.object(self_tests, 'tracked', return_value=[name]):
            source = Path(tmp) / name
            source.parent.mkdir(parents=True)
            source.write_text('import unittest\nclass Case(unittest.TestCase):\n'
                              '    def test_example(self): self.fail("executed")\n')
            (test,), missing = self_tests.collect(None, {})
            self.assertFalse(missing)
            _, ok, _, output = self_tests.run_one(*test)
            self.assertFalse(ok)
            self.assertIn('Ran 1 test', output)
            self.assertIn('AssertionError: executed', output)

    def test_python_host_runner_is_discovered(self):
        runner = 'package/Example/tests/run-example-host.py'
        with patch.object(self_tests, 'tracked', return_value=[runner]):
            tests, unrunnable = self_tests.collect(['Example'], {})
        self.assertEqual(tests, [('py', runner, None)])
        self.assertEqual(unrunnable, [])

    def test_suite_member_needs_no_standalone_build_line(self):
        runner = 'package/Example/tests/run-example-host.sh'
        member = 'package/Example/tests/covered_host.c'
        unregistered = 'package/Example/tests/new_host.c'
        with (
            patch.object(self_tests, 'tracked', return_value=[runner, member, unregistered]),
            patch.object(self_tests, 'build_line', return_value=None),
        ):
            tests, unrunnable = self_tests.collect(['Example'], {member: f'SUITE: {runner}'})

        self.assertEqual(tests, [('sh', runner, None), ('c', member, None)])
        self.assertEqual(unrunnable, [unregistered])

    def test_tracked_paths_with_non_ascii_and_quotes(self):
        path = 'scripts/ci/test-é"quoted.py'
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            tracked = root / path
            tracked.parent.mkdir(parents=True)
            tracked.touch()
            subprocess.run(['git', 'init', '-q', tmp], env=GIT_ENV, check=True)
            subprocess.run(['git', '-C', tmp, 'add', '--', path], env=GIT_ENV, check=True)
            with patch.object(self_tests, 'ROOT', root):
                self.assertEqual(self_tests.collect(None, {}), ([('py', path, None)], []))

    def test_build_line_quotes_scratch_path_and_keeps_other_arguments(self):
        class Scratch:
            def __enter__(self):
                return str(root / 'scratch folder')

            def __exit__(self, *exc):
                pass

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'scratch folder').mkdir()
            fake = root / 'cc'
            fake.write_text('#!/bin/sh\ncp ./program "$2"\n')
            fake.chmod(0o755)
            program = root / 'program'
            program.write_text('#!/bin/sh\nprintf "%s\\n" "$1"\n')
            program.chmod(0o755)
            line = ('cc -o ./example && ./example ./example.extra'
                    ' && ./example "$(printf %s ./example)"')
            with patch.object(self_tests, 'ROOT', root), \
                 patch.object(self_tests.tempfile, 'TemporaryDirectory', return_value=Scratch()), \
                 patch.dict(os.environ, {'PATH': tmp + os.pathsep + os.environ['PATH']}):
                _, ok, _, output = self_tests.run_one('c', 'example.c', line)

        self.assertTrue(ok, output)
        self.assertEqual(output.splitlines(), ['./example.extra', str(root / 'scratch folder/bin/example')])

    def test_timeout_preserves_output_from_both_streams(self):
        err = subprocess.TimeoutExpired([], 1, output=b'stdout\xff', stderr=b'stderr')
        with patch.object(self_tests.SuiteProcesses, 'run', side_effect=err):
            _, ok, _, output = self_tests.run_one('py', 'test-example.py', None)
        self.assertFalse(ok)
        self.assertIn('stdout\ufffd', output)
        self.assertIn('stderr', output)

    def test_timeout_removes_private_tmpdir_after_kill(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            parent_tmpdir = root / 'tmp'
            parent_tmpdir.mkdir()
            script = root / 'test-example.py'
            script.write_text(
                'import os, signal, time\n'
                'from pathlib import Path\n'
                'def on_term(*_):\n'
                '    Path("received-term").touch()\n'
                'signal.signal(signal.SIGTERM, on_term)\n'
                'tmp = Path(os.environ["TMPDIR"])\n'
                '(tmp / "left-behind").write_text("test data")\n'
                'print(tmp, flush=True)\n'
                'time.sleep(10)\n'
                'Path("finished").touch()\n'
            )
            with patch.object(self_tests, 'ROOT', root), patch.object(self_tests, 'TIMEOUT', 1), \
                 patch.object(tempfile, 'tempdir', str(parent_tmpdir)), \
                 patch.dict(os.environ, {'TMPDIR': str(parent_tmpdir)}):
                _, ok, _, output = self_tests.run_one('py', script.name, None)

            self.assertFalse(ok, output)
            timeout, child_tmpdir = output.splitlines()
            self.assertEqual(timeout, 'timeout after 1 s')
            self.assertEqual(Path(child_tmpdir).parent, parent_tmpdir)
            self.assertTrue((root / 'received-term').is_file())
            self.assertFalse((root / 'finished').exists())
            self.assertEqual(list(parent_tmpdir.iterdir()), [])

    def test_timed_out_wrapper_stops_its_background_jobs(self):
        paths = (self_tests.CHARGE_HOST_TESTS, 'tooling/test-ordinary.sh')
        for path in paths:
            with self.subTest(path=path), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                wrapper = root / path
                wrapper.parent.mkdir(parents=True)
                wrapper.write_text('sleep 30 &\nprintf "%s\\n" "$!"\nwait\n')
                with patch.object(self_tests, 'ROOT', root), patch.object(self_tests, 'TIMEOUT', 1), \
                     patch.dict(self_tests.TEST_TIMEOUTS, {path: 1}):
                    _, ok, _, output = self_tests.run_one('sh', path, None, 2)
                self.assertFalse(ok)
                timeout, child = output.splitlines()
                self.assertEqual(timeout, 'timeout after 1 s')
                self.assert_child_stopped(int(child))

    def assert_child_stopped(self, child):
        for _ in range(50):
            try:
                os.kill(child, 0)
            except ProcessLookupError:
                return
            time.sleep(0.02)
        os.kill(child, signal.SIGKILL)
        self.fail('background job survived suite shutdown')

    def test_signal_stops_active_suite_and_cancels_pending_suite(self):
        for sig in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(signal=sig), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                runner = root / 'scripts/ci/self-tests.py'
                runner.parent.mkdir(parents=True)
                shutil.copyfile(self_tests.__file__, runner)
                compute = root / 'tooling/pipeline/compute.py'
                compute.parent.mkdir(parents=True)
                shutil.copyfile(self_tests.ROOT / 'tooling/pipeline/compute.py', compute)
                first = runner.with_name('test-a.sh')
                first.write_text('sleep 30 &\nprintf "%s\\n" "$!" > active\nwait\n')
                second = runner.with_name('test-b.sh')
                second.write_text('touch pending-ran\n')
                subprocess.run(['git', 'init', '-q', tmp], env=GIT_ENV, check=True)
                subprocess.run(['git', '-C', tmp, 'add', 'scripts'], env=GIT_ENV, check=True)
                active = root / 'active'
                with subprocess.Popen([sys.executable, str(runner), '--jobs', '1'], stderr=subprocess.PIPE,
                                      env=dict(GIT_ENV, SELFTEST_TIMEOUT='10', PIANO_COMPUTE='mac')) as process:
                    deadline = time.monotonic() + 8
                    while not (active.exists() and active.stat().st_size) and time.monotonic() < deadline:
                        time.sleep(0.02)
                    self.assertTrue(active.exists() and active.stat().st_size, 'suite did not start')
                    child = int(active.read_text())
                    try:
                        process.send_signal(sig)
                        _, stderr = process.communicate(timeout=5)
                        self.assertEqual(process.returncode, 128 + sig, stderr)
                        self.assertFalse((root / 'pending-ran').exists())
                    finally:
                        if process.poll() is None:
                            process.kill()
                        self.assert_child_stopped(child)

    def test_list_reports_stale_skips_only_when_unfiltered(self):
        kept = 'scripts/ci/test-actual.py'
        stale = 'scripts/ci/test-obsolete.py'
        for choice in ([], ['--only', 'actual']):
            with self.subTest(choice=choice):
                output = io.StringIO()
                with patch.object(sys, 'argv', ['self-tests.py', '--list', *choice]), \
                     patch.object(self_tests, 'tracked', return_value=[kept]), \
                     patch.object(self_tests, 'load_skips', return_value={kept: 'reason', stale: 'reason'}), \
                     redirect_stdout(output):
                    self.assertEqual(self_tests.main(), 0)
                self.assertEqual(stale in output.getvalue(), not choice)

    def test_repeated_filters_select_the_union_without_duplicates(self):
        k27 = 'tooling/k27/test-one.py'
        k273 = 'tooling/k273/test-two.py'
        other = 'tooling/elsewhere/test-three.py'
        output = io.StringIO()
        with patch.object(sys, 'argv', ['self-tests.py', '--list', '--only', 'tooling/k273', '--only', 'test-one',
                                       '--only', 'test-two']), \
             patch.object(self_tests, 'tracked', return_value=[k27, k273, other]), \
             patch.object(self_tests, 'load_skips', return_value={}), redirect_stdout(output):
            self.assertEqual(self_tests.main(), 0)
        self.assertEqual([line.split()[-1] for line in output.getvalue().splitlines()], [k27, k273])

    def test_junit_escapes_attributes_and_handles_non_xml_output(self):
        failed = 'scripts/ci/test-"failure".py'
        skipped = 'scripts/ci/test-"skip".py'
        reason = 'quoted "skip" & reason'
        with tempfile.TemporaryDirectory() as tmp:
            junit = Path(tmp) / 'test.xml'
            with patch.object(sys, 'argv', ['self-tests.py', '--junit', str(junit)]), \
                 patch.object(self_tests, 'tracked', return_value=[failed, skipped]), \
                 patch.object(self_tests, 'load_skips', return_value={skipped: reason}), \
                 patch.object(self_tests, 'run_one', return_value=(failed, False, 1, 'bad\x1b < output')), \
                 redirect_stdout(io.StringIO()):
                self.assertEqual(self_tests.main(), 1)
            cases = {case.attrib['name']: case for case in ElementTree.parse(junit).getroot()}
        self.assertEqual(cases[failed].find('failure').text, 'bad\ufffd < output')
        self.assertEqual(cases[skipped].find('skipped').attrib['message'], reason)


class SchedulingTests(unittest.TestCase):
    def test_estimated_slow_suites_have_sufficient_timeout(self):
        for path, estimate in self_tests.ESTIMATED_SECONDS.items():
            if estimate > self_tests.TIMEOUT:
                with self.subTest(path=path):
                    self.assertGreaterEqual(self_tests.TEST_TIMEOUTS.get(path, self_tests.TIMEOUT), estimate)

    def test_runs_known_slow_suites_first_and_lists_in_discovery_order(self):
        priority = [
            'tooling/persist/test-k273-only.py',
            'package/PianoCamera/tests/run-camera-host.sh',
            'package/PianoPower/tests/run-charge-host.sh',
            'package/PianoA830/adreno830/tests/run-host-tests.py',
            'package/PianoVideo/tests/run-bringup-host.sh',
            'tooling/k27/test-cs-native4k.sh',
        ]
        fast = ['package/Example/test-fast.py', 'scripts/ci/test-fast.py']
        tracked = sorted(priority + fast)
        started = []

        def run_one(_kind, path, _line, _subjob_limit, _processes):
            started.append(path)
            return path, True, 0, ''

        with (
            patch.object(self_tests, 'tracked', return_value=tracked),
            patch.object(self_tests, 'load_skips', return_value={}),
            patch.object(self_tests, 'run_one', side_effect=run_one),
        ):
            listing = io.StringIO()
            with patch.object(sys, 'argv', ['self-tests.py', '--list']), redirect_stdout(listing):
                self.assertEqual(self_tests.main(), 0)
            self.assertEqual([line.split()[-1] for line in listing.getvalue().splitlines()], tracked)
            self.assertEqual(started, [])

            with patch.object(sys, 'argv', ['self-tests.py', '--jobs', '1']), redirect_stdout(io.StringIO()):
                self.assertEqual(self_tests.main(), 0)
            self.assertEqual(started, priority + fast)

    def test_shards_split_the_whole_list_and_only_selects_inside_the_shard(self):
        # By falling estimate each suite joins the shard with the least time so far: the two slowest go apart, the third
        # balances, and the unmeasured ones follow. The same split for every shard of a run, whatever its --only.
        k273 = 'tooling/persist/test-k273-only.py'
        charge = 'package/PianoPower/tests/run-charge-host.sh'
        a830 = 'package/PianoA830/adreno830/tests/run-host-tests.py'
        fast = ['package/Example/test-fast.py', 'scripts/ci/test-fast.py']
        tracked = sorted([k273, charge, a830] + fast)
        first, second = [k273, *fast], [charge, a830]
        started = []

        def run_one(_kind, path, _line, _subjob_limit, _processes):
            started.append(path)
            return path, True, 0, ''

        def run(*arguments):
            started.clear()
            with patch.object(sys, 'argv', ['self-tests.py', *arguments]), redirect_stdout(io.StringIO()):
                return self_tests.main()

        with (
            patch.object(self_tests, 'tracked', return_value=tracked),
            patch.object(self_tests, 'load_skips', return_value={}),
            patch.object(self_tests, 'run_one', side_effect=run_one),
        ):
            self.assertEqual(run('--jobs', '1', '--shard', '1/2'), 0)
            self.assertEqual(started, first)
            self.assertEqual(run('--jobs', '1', '--shard', '2/2'), 0)
            self.assertEqual(started, second)
            self.assertEqual(sorted(first + second), tracked)
            with tempfile.TemporaryDirectory() as tmp:
                junit = Path(tmp) / 'shard.xml'
                self.assertEqual(run('--jobs', '1', '--shard', '2/2', '--only', 'package/PianoA830', '--junit', str(junit)), 0)
                self.assertEqual(started, [a830])
                self.assertEqual(ElementTree.parse(junit).getroot().get('name'), 'self-tests shard 2/2')
        for shard in ('3/2', '0/2', '1', 'a/2'):
            with self.subTest(shard=shard), patch.object(sys, 'stderr', io.StringIO()), self.assertRaises(SystemExit):
                run('--shard', shard)

    def test_pool_refills_while_longest_suite_is_running(self):
        longest = 'tooling/persist/test-k273-only.py'
        second = 'package/PianoPower/tests/run-charge-host.sh'
        fast = 'scripts/ci/test-fast.py'
        first_wave = threading.Barrier(2)
        fast_started = threading.Event()
        started = []

        def run_one(_kind, path, _line, _subjob_limit, _processes):
            started.append(path)
            if path in (longest, second):
                first_wave.wait(timeout=5)
            if path == longest and not fast_started.wait(timeout=5):
                raise AssertionError('the free worker did not start the next suite')
            if path == fast:
                fast_started.set()
            return path, True, 0, ''

        with (
            patch.object(sys, 'argv', ['self-tests.py', '--jobs', '2']),
            patch.object(self_tests, 'tracked', return_value=sorted([longest, second, fast])),
            patch.object(self_tests, 'load_skips', return_value={}),
            patch.object(self_tests, 'run_one', side_effect=run_one),
            redirect_stdout(io.StringIO()),
        ):
            self.assertEqual(self_tests.main(), 0)
        self.assertCountEqual(started[:2], [longest, second])
        self.assertEqual(started[2:], [fast])

    def test_inner_jobs_share_only_spare_cpu_slots(self):
        paths = sorted(self_tests.PARALLEL_SHELL_SUITES)
        limits = {}

        def run_one(_kind, path, _line, subjob_limit, _processes):
            limits[path] = subjob_limit
            return path, True, 0, ''

        for jobs, extra, expected in [('3', [], 1), ('2', [], 2), ('3', ['--only', 'run-charge-host'], 4)]:
            with self.subTest(jobs=jobs, extra=extra):
                limits.clear()
                with (
                    patch.object(sys, 'argv', ['self-tests.py', '--jobs', jobs, *extra]),
                    patch.object(self_tests.os, 'cpu_count', return_value=4),
                    patch.object(self_tests, 'tracked', return_value=paths),
                    patch.object(self_tests, 'load_skips', return_value={}),
                    patch.object(self_tests, 'run_one', side_effect=run_one),
                    redirect_stdout(io.StringIO()),
                ):
                    self.assertEqual(self_tests.main(), 0)
                selected = [self_tests.CHARGE_HOST_TESTS] if extra else paths
                self.assertEqual(limits, dict.fromkeys(selected, expected))


class SlowestTests(unittest.TestCase):
    def test_suite_without_a_verdict_runs_again_alone_and_only_once(self):
        """Exit 75 is "the host was too slow": one more run, after every other test, decides."""
        for second, status in ((0, 0), (1, 1), (75, 1)):
            with self.subTest(second=second), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / 'tests').mkdir()
                (root / 'tests/test-void.sh').write_text(
                    f'cd "{tmp}"; if [ -e once ]; then echo second >> order; exit {second}; fi\n'
                    'touch once; echo "VOID: host too slow"; exit 75\n')
                (root / 'tests/test-other.sh').write_text(f'cd "{tmp}"; sleep 0.5; echo other >> order\n')
                output, junit = io.StringIO(), root / 'junit.xml'
                with patch.object(self_tests, 'ROOT', root), \
                     patch.object(self_tests, 'tracked', return_value=['tests/test-void.sh', 'tests/test-other.sh']), \
                     patch.object(self_tests, 'load_skips', return_value={}), \
                     patch.object(sys, 'argv', ['self-tests.py', '--jobs', '2', '--junit', str(junit)]), redirect_stdout(output):
                    self.assertEqual(self_tests.main(), status, output.getvalue())
                self.assertEqual((root / 'order').read_text(), 'other\nsecond\n')
                self.assertRegex(output.getvalue(), r'VOID +[0-9.]+s tests/test-void.sh')
                self.assertIn(f'{2 - status} passed, {status} failed', output.getvalue())
                self.assertEqual(ElementTree.parse(junit).getroot().get('tests'), '2')

    def test_reports_ten_slowest_at_end_even_on_failure(self):
        paths = [f'scripts/ci/test-{i:02d}.py' for i in range(12)]
        tests = [('py', path, None) for path in reversed(paths)]
        durations = dict(zip(paths, [2.5, 4.5, 4.5, 6.5, 8.5, 10.5, 12.5, 14.5, 16.5, 18.5, 20.5, 22.5]))

        def run_one(_kind, path, _line, _subjob_limit, _processes):
            ok = path != paths[-1]
            return path, ok, durations[path], '' if ok else 'test failed'

        output = io.StringIO()
        with (
            patch.object(sys, 'argv', ['self-tests.py', '--jobs', '2']),
            patch.object(self_tests, 'collect', return_value=(tests, [])),
            patch.object(self_tests, 'load_skips', return_value={}),
            patch.object(self_tests, 'run_one', side_effect=run_one),
            redirect_stdout(output),
        ):
            self.assertEqual(self_tests.main(), 1)

        summary = output.getvalue().splitlines()[-11:]
        self.assertEqual(summary[0], 'Slowest 10 tests:')
        # The two tied tests compete for the tenth spot, so the earlier path wins.
        expected_paths = [*reversed(paths[3:]), paths[1]]
        self.assertEqual([line.split() for line in summary[1:]], [
            [f'{durations[path]:.1f}s', path] for path in expected_paths
        ])


if __name__ == '__main__':
    unittest.main()
