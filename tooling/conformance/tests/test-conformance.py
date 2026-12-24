#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host self-test of tooling/conformance: the runner against a fake suite that passes, fails, skips, crashes, aborts and hangs
on command, on the local (oracle) target and on a simulated tablet (an ssh wrapper that runs the command locally, so the
push / sums / fetch / lock path is the real one). Checks crash isolation (culprit + resume after it), the hang watchdog, the
zero-progress stop, resume after an interrupted run, the oracle diff with expectations (NEW / known / fixed and the exit
status), the percase and matrix kinds (pixel tolerance) and the parsers. Set CONFORMANCE_SANITIZE=1 to build the fake suite
with ASan/UBSan."""
import collections
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent
sys.path.insert(0, str(TOOL))
import conformance as cf  # noqa: E402

CASES = ['Fake.Pass1', 'Fake.Fail1', 'Fake.Crash1', 'Fake.Pass2', 'Fake.Hang1', 'Fake.Pass3', 'Fake.Skip1', 'Fake.Abort1',
         'Fake.Pass4', 'Fake.PadFail1', 'Fake.PadCrash1', 'Fake.PadSkip1', 'Fake.Pass5']


class Base(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix='conformance-test-'))
        cls.bin = cls.tmp / 'bin' / 'fake'
        cls.bin.mkdir(parents=True)
        flags = ['-O1', '-g', '-Wall', '-Wextra', '-Werror']
        if os.environ.get('CONFORMANCE_SANITIZE'):
            flags += ['-fsanitize=address,undefined', '-fno-sanitize-recover=undefined']
        subprocess.run(['clang'] + flags + [str(TOOL / 'fake' / 'fake_suite.c'), '-o', str(cls.bin / 'fake_suite')], check=True)
        (cls.bin / 'cases.tsv').write_text(''.join(f'{c}\t--one {c}\n' for c in CASES))
        (cls.bin / 'cases-link.tsv').symlink_to('cases.tsv')  # bundles hold symlinks (piglit's lib.dylib -> lib.0.dylib)
        wrapper = cls.tmp / 'fake-ssh.sh'
        wrapper.write_text('#!/bin/bash\n# fake ssh wrapper: WRAPPER PAD CMD runs CMD here\nshift\nexec /bin/bash -c "$1"\n')
        wrapper.chmod(0o755)
        cls.env = dict(os.environ, CONFORMANCE_SSH=str(wrapper), CONFORMANCE_LOCK_DIR=str(cls.tmp / 'locks'),
                       CONFORMANCE_LOCK_POLL_S='0.2', FAKE_CASES=','.join(CASES))
        if os.environ.get('CONFORMANCE_SANITIZE'):  # the fake's deliberate SIGSEGV stays a SIGSEGV (not ASan's abort)
            cls.env['ASAN_OPTIONS'] = 'handle_segv=0'
        (cls.tmp / 'locks').mkdir()
        cls.spec = {'name': 'fake-gtest', 'kind': 'gtest', 'bundle': 'fake', 'program': 'fake_suite',
                    'list_args': ['--gtest_list_tests'], 'run_args': ['--gtest_filter=__GTESTFILTER__'],
                    'normalize': [['/Metal_.*$', '/Metal_GPU']], 'shard_size': 4, 'case_timeout': 2}
        cls.spec_path = cls.tmp / 'fake-gtest.json'
        cls.spec_path.write_text(json.dumps(cls.spec))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def cli(self, *args, env=None, check=None):
        e = dict(self.env)
        e.update(env or {})
        p = subprocess.run([sys.executable, str(TOOL / 'conformance.py')] + [str(a) for a in args], capture_output=True, env=e,
                           timeout=600)
        if check is not None:
            self.assertEqual(p.returncode, check, p.stdout.decode()[-3000:] + p.stderr.decode()[-3000:])
        return p

    def results(self, run_dir):
        return {json.loads(ln)['case']: json.loads(ln) for ln in Path(run_dir, 'results.jsonl').read_text().splitlines()}


class GtestRuns(Base):
    def test_1_oracle_and_pad_and_report(self):
        o = self.tmp / 'oracle'
        self.cli('run', '--suite', self.spec_path, '--target', 'mac', '--run-dir', o, '--bin-root', self.tmp / 'bin',
                 '--jobs', '2', check=0)
        r = self.results(o)
        self.assertEqual(len(r), len(CASES))
        st = {k.split('/')[0]: v['status'] for k, v in r.items()}
        self.assertEqual(st['Fake.Pass1'], 'pass')
        self.assertEqual(st['Fake.Fail1'], 'fail')
        self.assertEqual(st['Fake.Crash1'], 'crash')
        self.assertEqual(r['Fake.Crash1/Metal_GPU']['signal'], 11)
        self.assertEqual(st['Fake.Abort1'], 'crash')
        self.assertEqual(st['Fake.Hang1'], 'timeout')
        self.assertEqual(st['Fake.Skip1'], 'skip')
        self.assertEqual(st['Fake.PadFail1'], 'pass')
        self.assertEqual(st['Fake.Pass5'], 'pass')
        self.assertTrue(all(k.endswith('/Metal_GPU') for k in r))
        # the simulated tablet: other adapter name, FAKE_ROLE=pad, pushed through the wrapper, under the pad lock
        d = self.tmp / 'pad'
        p = self.cli('run', '--suite', self.spec_path, '--target', 'pad9', '--run-dir', d, '--bin-root', self.tmp / 'bin',
                     '--pad-root', self.tmp / 'padroot', '--no-busy-check', '--no-log', '--env', 'FAKE_ROLE=pad',
                     env={'FAKE_ADAPTER': 'Piano_A830_Direct'}, check=0)
        self.assertIn(b'lock', p.stdout)
        self.assertFalse((self.tmp / 'locks' / 'pad9.lock').exists(), 'lock released')
        self.assertTrue((self.tmp / 'padroot' / 'bin' / 'fake' / 'fake_suite').exists(), 'pushed')
        rd = self.results(d)
        self.assertEqual(rd['Fake.PadFail1/Metal_GPU']['status'], 'fail')
        self.assertEqual(rd['Fake.PadCrash1/Metal_GPU']['status'], 'crash')
        self.assertEqual(rd['Fake.PadSkip1/Metal_GPU']['status'], 'skip')
        self.assertTrue(rd['Fake.PadFail1/Metal_GPU']['actual'].endswith('Piano_A830_Direct'))
        meta = json.loads((d / 'run.json').read_text())
        self.assertIsNone(meta['stop_reason'])
        # report: three NEW differences (regress, crash, capability), exit 3
        p = self.cli('report', '--oracle', o, '--run', d, check=3)
        rep = json.loads((d / 'report' / 'report.json').read_text())
        self.assertEqual(rep['new'], 3)
        cls = sorted(g['cls'] for g in rep['groups'])
        self.assertEqual(cls, ['capability', 'crash', 'regress'])
        reg = [g for g in rep['groups'] if g['cls'] == 'regress'][0]
        self.assertIn('Expected: N, actual: N', reg['signature'])
        self.assertEqual((d / 'report' / f'{reg["id"]}.cases').read_text().split(), ['Fake.PadFail1/Metal_GPU'])
        # expectations: two known, one fixed (an expected defect that now matches), exit 3 for the remaining one
        exp = self.tmp / 'exp.txt'
        exp.write_text('# pattern\tclasses\tid\tnote\nFake.PadFail*\tregress\tW-T1\tknown\nFake.PadCrash*\tcrash\tW-T2\tknown\n'
                       'Fake.Pass2*\t*\tW-T3\tfixed one\nNever.*\t*\tW-T4\tstale\n')
        self.cli('report', '--oracle', o, '--run', d, '--expectations', exp, check=3)
        rep = json.loads((d / 'report' / 'report.json').read_text())
        self.assertEqual((rep['new'], rep['known']), (1, 2))
        self.assertEqual([f['case'] for f in rep['fixed']], ['Fake.Pass2/Metal_GPU'])
        self.assertEqual(rep['stale_expectations'], ['Never.*'])
        exp.write_text(exp.read_text() + 'Fake.PadSkip*\tcapability\tW-T5\tknown\n')
        self.cli('report', '--oracle', o, '--run', d, '--expectations', exp, check=0)
        # triage: solo reruns of the NEW groups' cases on the simulated tablet
        exp.write_text('Fake.PadSkip*\tcapability\tW-T5\tknown\n')
        self.cli('report', '--oracle', o, '--run', d, '--expectations', exp, check=3)
        self.cli('triage', '--suite', self.spec_path, '--target', 'pad9', '--run-dir', d, '--pad-root', self.tmp / 'padroot',
                 '--no-busy-check', check=0)
        tri = [json.loads(ln) for ln in (d / 'triage.jsonl').read_text().splitlines()]
        self.assertEqual(sorted((t['case'], t['status']) for t in tri),
                         [('Fake.PadCrash1/Metal_GPU', 'crash'), ('Fake.PadFail1/Metal_GPU', 'fail')])
        self.cli('report', '--oracle', o, '--run', d, '--expectations', exp, check=3)
        rep = json.loads((d / 'report' / 'report.json').read_text())
        self.assertTrue(all(g['solo_repro'] == 1 for g in rep['groups'] if not g['known']))
        # a capability difference reproduces when the device declines the case again
        self.cli('triage', '--suite', self.spec_path, '--target', 'pad9', '--run-dir', d, '--pad-root', self.tmp / 'padroot',
                 '--no-busy-check', '--include-known', check=0)
        tri = [json.loads(ln) for ln in (d / 'triage.jsonl').read_text().splitlines()]
        cap = [t for t in tri if t['case'] == 'Fake.PadSkip1/Metal_GPU']
        self.assertTrue(cap and cap[-1]['status'] == 'skip' and cap[-1]['repro'], cap)

    def test_7_triage_bisects_shard_prefix(self):
        """a failure that needs an earlier case of its shard: triage finds the two-case list"""
        cases = ['Fake.Pass1', 'Fake.Poison1', 'Fake.Pass2', 'Fake.Pass3', 'Fake.PadAfter1', 'Fake.Pass4']
        spec = dict(self.spec, name='fake-state', shard_size=10)
        sp = self.tmp / 'fake-state.json'
        sp.write_text(json.dumps(spec))
        env = {'FAKE_CASES': ','.join(cases)}
        o, d = self.tmp / 'state-oracle', self.tmp / 'state-pad'
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', o, '--bin-root', self.tmp / 'bin', env=env, check=0)
        self.cli('run', '--suite', sp, '--target', 'pad5', '--run-dir', d, '--bin-root', self.tmp / 'bin', '--pad-root',
                 self.tmp / 'padroot5', '--no-busy-check', '--no-log', '--env', 'FAKE_ROLE=pad', env=env, check=0)
        self.cli('report', '--oracle', o, '--run', d, env=env, check=3)
        self.cli('triage', '--suite', sp, '--target', 'pad5', '--run-dir', d, '--pad-root', self.tmp / 'padroot5',
                 '--no-busy-check', env=env, check=0)
        tri = [json.loads(ln) for ln in (d / 'triage.jsonl').read_text().splitlines()]
        self.assertEqual(len(tri), 1)
        self.assertEqual((tri[0]['mode'], tri[0]['repro']), ('prefix', True))
        self.assertEqual(tri[0]['repro_list'], ['Fake.Poison1/Metal_GPU', 'Fake.PadAfter1/Metal_GPU'])
        p = self.cli('triage', '--suite', sp, '--target', 'pad5', '--run-dir', d, '--pad-root', self.tmp / 'padroot5',
                     '--no-busy-check', env=env, check=0)   # resumed: what was triaged is not rerun
        self.assertIn('triage: 0 cases', p.stdout.decode() + p.stderr.decode())
        self.assertEqual(len((d / 'triage.jsonl').read_text().splitlines()), 1)
        self.cli('report', '--oracle', o, '--run', d, env=env, check=3)
        rep = json.loads((d / 'report' / 'report.json').read_text())
        g = [g for g in rep['groups'] if not g['known']][0]
        self.assertEqual((g['repro_mode'], g['solo_repro']), ('prefix', 0))
        self.assertEqual((d / 'report' / f'{g["id"]}.repro').read_text().split(),
                         ['Fake.Poison1/Metal_GPU', 'Fake.PadAfter1/Metal_GPU'])

    def test_2_resume(self):
        d = self.tmp / 'resume'
        self.cli('run', '--suite', self.spec_path, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin',
                 '--max-shards', '1', check=2)
        n1 = len((d / 'results.jsonl').read_text().splitlines())
        self.assertGreater(n1, 0)
        self.assertLess(n1, len(CASES))
        self.cli('run', '--suite', self.spec_path, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin', check=0)
        lines = (d / 'results.jsonl').read_text().splitlines()
        names = [json.loads(ln)['case'] for ln in lines]
        self.assertEqual(len(names), len(set(names)), 'no case recorded twice')
        self.assertEqual(len(names), len(CASES))

    def test_3_setup_failure_stops(self):
        d = self.tmp / 'setup'
        p = self.cli('run', '--suite', self.spec_path, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin',
                     '--env', 'FAKE_SETUP_CRASH=1', check=2)
        meta = json.loads((d / 'run.json').read_text())
        self.assertTrue(meta['stop_reason'].startswith('SETUP-FAILURE'), meta['stop_reason'])
        self.assertEqual(len((d / 'results.jsonl').read_text().splitlines()), 3)
        self.assertIn(b'SETUP-FAILURE', p.stdout)

    def test_4_filters_and_cases_file(self):
        d = self.tmp / 'filter'
        cases = self.tmp / 'cases.txt'
        cases.write_text('Fake.Pass*\nFake.Skip1/Metal_GPU\n')
        self.cli('run', '--suite', self.spec_path, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin',
                 '--cases', cases, '--filter=-Fake.Pass5*', check=0)
        self.assertEqual(sorted(self.results(d)), sorted(f'{c}/Metal_GPU' for c in
                                                         ['Fake.Pass1', 'Fake.Pass2', 'Fake.Pass3', 'Fake.Pass4', 'Fake.Skip1']))

    def test_5_lock_wait_limit(self):
        lock = self.tmp / 'locks' / 'pad8.lock'
        lock.mkdir()
        (lock / 'owner').write_text('another lane, PID 1, now\n')
        try:
            p = self.cli('run', '--suite', self.spec_path, '--target', 'pad8', '--run-dir', self.tmp / 'locked', '--bin-root',
                         self.tmp / 'bin', '--pad-root', self.tmp / 'padroot8', '--no-busy-check', '--max-wait-min', '0.01',
                         check=2)
            self.assertIn(b'another lane', p.stdout)
            self.assertTrue((lock / 'owner').exists(), 'a held lock is never broken')
            self.assertFalse((self.tmp / 'padroot8').exists(), 'nothing ran without the lock')
        finally:
            (lock / 'owner').unlink()
            lock.rmdir()


    def test_6_candidate_push(self):
        """--candidate pushes only the bundle and the interposer (not their folders) and sets the redirect env."""
        src = self.tmp / 'cand-src'
        macos = src / 'NativeAdrenoMetal.bundle' / 'Contents' / 'MacOS'
        macos.mkdir(parents=True)
        (src / 'unrelated.bin').write_bytes(b'x' * 1000)
        (src / 'c.c').write_text('int who(void) { return 2; }\n')
        subprocess.run(['clang', '-dynamiclib', str(src / 'c.c'), '-o', str(macos / 'NativeAdrenoMetal')], check=True)
        subprocess.run(['clang', '-dynamiclib', str(TOOL / 'redirect' / 'redirect_nam.c'), '-o', str(src / 'redirect_nam.dylib')],
                       check=True)
        d, root = self.tmp / 'cand', self.tmp / 'padroot7'
        self.cli('run', '--suite', self.spec_path, '--target', 'pad7', '--run-dir', d, '--bin-root', self.tmp / 'bin',
                 '--pad-root', root, '--no-busy-check', '--no-log', '--filter=Fake.Pass1*',
                 '--candidate', src / 'NativeAdrenoMetal.bundle', '--redirect-dylib', src / 'redirect_nam.dylib', check=0)
        self.assertTrue((root / 'bin/_cand/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal').is_file())
        self.assertTrue((root / 'bin/_redirect/redirect_nam.dylib').is_file())
        self.assertFalse((root / 'bin/_cand/unrelated.bin').exists())
        self.assertFalse((root / 'bin/_redirect/unrelated.bin').exists())
        env = json.loads((d / 'run.json').read_text())['env']
        self.assertTrue(env['DYLD_INSERT_LIBRARIES'].endswith('/bin/_redirect/redirect_nam.dylib'))
        self.assertTrue(env['PIANO_ALT_NAM_EXEC'].endswith('/bin/_cand/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal'))
        self.assertEqual(self.results(d)['Fake.Pass1/Metal_GPU']['status'], 'pass')

    def test_8_night_script(self):
        """night.sh: run, report, triage, report against the newest oracle; summary names the NEW differences"""
        w = self.tmp / 'nightwork'
        (w / 'oracle').mkdir(parents=True)
        specs = self.tmp / 'nightspecs'
        specs.mkdir()
        (specs / 'fake-gtest.json').write_text(json.dumps(self.spec))
        self.cli('run', '--suite', specs / 'fake-gtest.json', '--target', 'mac', '--run-dir', w / 'oracle' / 'fake-gtest-mac-r1',
                 '--bin-root', self.tmp / 'bin', check=0)
        (w / 'bin').symlink_to(self.tmp / 'bin')
        env = dict(self.env, CONFORMANCE_SUITES=str(specs), FAKE_ADAPTER='Piano_A830_Direct',
                   CONFORMANCE_NIGHT_ARGS=f'--max-hold-min 0 --no-busy-check --pad-root {self.tmp / "padroot3"}',
                   CONFORMANCE_RUN_ARGS='--no-log --env FAKE_ROLE=pad')
        p = subprocess.run(['/bin/bash', str(TOOL / 'night.sh'), 'pad3', str(w), 'fake-gtest', 'missing-suite'], capture_output=True,
                           env=env, timeout=600)
        out = p.stdout.decode()
        self.assertEqual(p.returncode, 0, out[-3000:] + p.stderr.decode()[-2000:])
        self.assertIn('night: fake-gtest: NEW differences', out)
        self.assertIn('night: missing-suite: no oracle', out)
        run = w / 'runs' / 'fake-gtest-pad3-night'
        self.assertTrue((run / 'triage.jsonl').exists())
        rep = json.loads((run / 'report' / 'report.json').read_text())
        self.assertTrue(any(g['solo_tried'] for g in rep['groups']))
        self.assertFalse((self.tmp / 'locks' / 'pad3.lock').exists())

    def test_9_signal_stops_after_shard(self):
        """SIGTERM: no new shard, the running ones are recorded, exit 2; nothing is written after the process ends"""
        import signal
        import time
        cases = [f'Fake.Slow{i}' for i in range(12)]
        spec = dict(self.spec, name='fake-slow', shard_size=2)
        sp = self.tmp / 'fake-slow.json'
        sp.write_text(json.dumps(spec))
        d = self.tmp / 'sig'
        p = subprocess.Popen([sys.executable, str(TOOL / 'conformance.py'), 'run', '--suite', str(sp), '--target', 'mac',
                              '--run-dir', str(d), '--bin-root', str(self.tmp / 'bin'), '--jobs', '2'],
                             env=dict(self.env, FAKE_CASES=','.join(cases)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        res = d / 'results.jsonl'
        t0 = time.time()
        while not (res.exists() and res.read_text().strip()) and time.time() - t0 < 60:
            time.sleep(0.2)
        p.send_signal(signal.SIGTERM)
        out, _ = p.communicate(timeout=60)
        self.assertEqual(p.returncode, 2, out.decode()[-2000:])
        self.assertIn(b'SIGNAL', out)
        n = len(res.read_text().splitlines())
        self.assertTrue(2 <= n < len(cases), n)
        time.sleep(3)
        self.assertEqual(len(res.read_text().splitlines()), n, 'no record after the runner ended')
        self.assertIn('SIGNAL', json.loads((d / 'run.json').read_text())['stop_reason'])

    def test_11_crash_storm_defers_the_group(self):
        """a group that crashes shard after shard is deferred after --storm shards; the run completes the rest, the report
        lists the deferred group, --retry-deferred --storm 0 runs them"""
        storm = [f'Storm.Crash{i}' for i in range(12)]
        cases = ['Fake.Pass1'] + storm + ['Fake.Pass2', 'Fake.Pass3']
        env = {'FAKE_CASES': ','.join(cases)}
        spec = dict(self.spec, name='fake-storm', shard_size=4)
        sp = self.tmp / 'fake-storm.json'
        sp.write_text(json.dumps(spec))
        o, d = self.tmp / 'storm-oracle', self.tmp / 'storm'
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', o, '--bin-root', self.tmp / 'bin', '--storm', '0', env=env,
                 check=0)
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin', '--storm', '3', env=env,
                 check=0)
        st = collections.Counter(v['status'] for v in self.results(d).values())
        self.assertEqual(st, {'crash': 3, 'deferred': 9, 'pass': 3})
        self.cli('report', '--oracle', o, '--run', d, check=0)   # crash on both sides is no difference; deferred is not-run
        rep = json.loads((d / 'report' / 'report.json').read_text())
        self.assertEqual(rep['deferred'], {'Storm': 9})
        self.assertEqual(rep['counts'].get('not-run'), 9)
        self.assertIn('Deferred after a crash storm', (d / 'report' / 'report.md').read_text())
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin', '--retry-deferred',
                 '--storm', '0', env=env, check=0)
        st = collections.Counter(v['status'] for v in self.results(d).values())
        self.assertEqual(st, {'crash': 12, 'pass': 3})
        # crashes far apart (each shard records more than 3 cases first) are no storm, even with --storm 1
        spread = [f'Spread.{"Crash" if i % 6 == 5 else "Pass"}{i}' for i in range(18)]
        spec2 = dict(self.spec, name='fake-spread', shard_size=8)
        sp2 = self.tmp / 'fake-spread.json'
        sp2.write_text(json.dumps(spec2))
        d2 = self.tmp / 'spread'
        self.cli('run', '--suite', sp2, '--target', 'mac', '--run-dir', d2, '--bin-root', self.tmp / 'bin', '--storm', '1',
                 env={'FAKE_CASES': ','.join(spread)}, check=0)
        st = collections.Counter(v['status'] for v in self.results(d2).values())
        self.assertEqual(st, {'crash': 3, 'pass': 15})

    def test_10_gui_session(self):
        """--gui-session: list and shards go through the GUI wrapper with only the secret on stdin; the case file is put
        first; the secret never reaches a file; a refused launch stops the run (resumable) with nothing recorded"""
        secret, wrong = self.tmp / 'gui.secret', self.tmp / 'gui-wrong.secret'
        secret.write_text('fake-secret-1223\n')
        wrong.write_text('not-it\n')
        mark = self.tmp / 'gui-mark.txt'
        wrap = ("/bin/sh -c 'IFS= read -r pw; [ \"$pw\" = fake-secret-1223 ] || "
                "{ echo \"sudo: 1 incorrect password attempt\" >&2; exit 1; }; echo x >> \"$GUI_MARK\"; exec \"$@\"' gui")
        env = {'CONFORMANCE_GUI_WRAP': wrap, 'GUI_MARK': str(mark), 'FAKE_ADAPTER': 'Piano_A830_Direct'}
        d, root = self.tmp / 'gui', self.tmp / 'padroot-gui'
        common = ['run', '--suite', self.spec_path, '--target', 'pad7', '--run-dir', d, '--bin-root', self.tmp / 'bin',
                  '--pad-root', root, '--no-busy-check', '--no-log', '--env', 'FAKE_ROLE=pad']
        self.cli(*common, '--gui-session', secret, '--max-shards', '1', env=env, check=2)
        n1 = len(self.results(d))
        self.assertEqual(n1, 3)  # Pass1 Fail1 Crash1; Pass2 is queued again after the crash
        self.assertEqual(len(mark.read_text().split()), 2, 'list + one shard went through the wrapper')
        p = self.cli(*common, '--gui-session', wrong, env=env, check=2)
        self.assertIn(b'GUI-session launch failed', p.stdout + p.stderr)
        self.assertIn(b'incorrect password', p.stdout + p.stderr)
        self.assertEqual(len(self.results(d)), n1, 'nothing recorded by a refused launch')
        self.cli(*common, '--gui-session', secret, env=env, check=0)
        r = self.results(d)
        self.assertEqual(len(r), len(CASES))
        self.assertEqual(r['Fake.PadFail1/Metal_GPU']['status'], 'fail')
        self.assertEqual(r['Fake.Crash1/Metal_GPU']['status'], 'crash')
        self.assertEqual(r['Fake.Pass5/Metal_GPU']['status'], 'pass')
        self.assertTrue(json.loads((d / 'run.json').read_text())['gui_session'])
        leaked = [f for top in (d, root) for f in top.rglob('*') if f.is_file() and b'fake-secret' in f.read_bytes()]
        self.assertEqual(leaked, [])
        left = list(root.rglob('*.cases.in'))
        self.assertEqual(len(left), 1, 'only the refused shard left its put case file (inert: shard ids are not reused)')
        self.assertFalse(left[0].with_name(left[0].name.split('.')[0] + '.end').exists(), 'and that shard never ran')


class OtherKinds(Base):
    def test_deqp(self):
        """dEQP kind: host-made case list file, caselist + qpa log per shard, crash culprit from the open qpa record."""
        names = [f'dEQP-FAKE.{c.split(".")[1]}' for c in CASES]
        names.insert(3, 'dEQP-FAKE.Stop1')  # ends the run after itself: the rest of its shard must be queued again
        (self.bin / 'deqp-cases.txt').write_text('\n'.join(names) + '\n')
        spec = {'name': 'fake-deqp', 'kind': 'deqp', 'bundle': 'fake', 'program': 'fake_suite', 'list_file': 'deqp-cases.txt',
                'run_args': ['--deqp-caselist-file=__CASEFILE__', '--deqp-log-filename=__SHARDDIR__/test.qpa'],
                'shard_size': 5, 'case_timeout': 2, 'group_depth': 1}
        sp = self.tmp / 'fake-deqp.json'
        sp.write_text(json.dumps(spec))
        o, d = self.tmp / 'deqp-oracle', self.tmp / 'deqp-pad'
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', o, '--bin-root', self.tmp / 'bin', check=0)
        self.cli('run', '--suite', sp, '--target', 'pad6', '--run-dir', d, '--bin-root', self.tmp / 'bin', '--pad-root',
                 self.tmp / 'padroot6', '--no-busy-check', '--no-log', '--env', 'FAKE_ROLE=pad', check=0)
        ro, rd = self.results(o), self.results(d)
        self.assertEqual(len(ro), len(CASES) + 1)
        self.assertEqual(ro['dEQP-FAKE.Stop1']['status'], 'fail')
        self.assertNotIn('missing', {v['status'] for v in ro.values()})
        self.assertEqual({k: v['status'] for k, v in ro.items() if k.split('.')[1] in ('Pass1', 'Fail1', 'Skip1', 'Crash1', 'Hang1')},
                         {'dEQP-FAKE.Pass1': 'pass', 'dEQP-FAKE.Fail1': 'fail', 'dEQP-FAKE.Skip1': 'skip',
                          'dEQP-FAKE.Crash1': 'crash', 'dEQP-FAKE.Hang1': 'timeout'})
        self.assertIn('Image comparison failed', ro['dEQP-FAKE.Fail1']['detail'])
        self.assertEqual(rd['dEQP-FAKE.PadCrash1']['status'], 'crash')
        self.assertEqual(rd['dEQP-FAKE.PadSkip1']['status'], 'skip')
        p = self.cli('report', '--oracle', o, '--run', d, check=3)
        rep = json.loads((d / 'report' / 'report.json').read_text())
        # --oracle-select: only what the Mac passed or failed
        d2 = self.tmp / 'deqp-pad-sel'
        self.cli('run', '--suite', sp, '--target', 'pad6', '--run-dir', d2, '--bin-root', self.tmp / 'bin', '--pad-root',
                 self.tmp / 'padroot6', '--no-busy-check', '--no-log', '--oracle-select', f'{o}:pass,fail',
                 '--filter=-*Hang*', check=0)
        r2 = self.results(d2)
        self.assertNotIn('dEQP-FAKE.Skip1', r2)
        self.assertNotIn('dEQP-FAKE.Crash1', r2)
        self.assertIn('dEQP-FAKE.Fail1', r2)
        self.assertIn('dEQP-FAKE.PadSkip1', r2)
        self.cli('report', '--oracle', o, '--run', d2, check=None)
        counts2 = json.loads((d2 / 'report' / 'report.json').read_text())['counts']
        self.assertNotIn('absent-device', counts2, 'listed but not selected is not "absent-device"')
        self.assertGreaterEqual(counts2.get('not-run', 0), 3)   # Skip1, Crash1 (oracle), Hang1 (filter)
        self.assertEqual(sorted((g['cls'], g['n']) for g in rep['groups'] if not g['known']),
                         [('capability', 1), ('crash', 1), ('regress', 1)], p.stdout.decode()[-2000:])

    def test_percase(self):
        spec = {'name': 'fake-percase', 'kind': 'percase', 'bundle': 'fake', 'program': 'fake_suite', 'list_file': 'cases.tsv',
                'shard_size': 5, 'case_timeout': 2}
        sp = self.tmp / 'percase.json'
        sp.write_text(json.dumps(spec))
        d = self.tmp / 'pc'
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin', check=0)
        r = {k: v['status'] for k, v in self.results(d).items()}
        self.assertEqual(r['Fake.Pass1'], 'pass')
        self.assertEqual(r['Fake.Fail1'], 'fail')
        self.assertEqual(r['Fake.Skip1'], 'skip')
        self.assertEqual(r['Fake.Crash1'], 'crash')
        self.assertEqual(r['Fake.Abort1'], 'crash')
        self.assertEqual(r['Fake.Hang1'], 'timeout')
        self.assertEqual(len(r), len(CASES))

    def test_logwin_reads_the_shard_window(self):
        """padside logwin: the shard's start/end times reach `log show` (an empty start made every tablet log empty)"""
        root = self.tmp / 'lwroot'
        ps = str(TOOL / 'padside.sh')
        p = subprocess.run(['/bin/bash', ps, 'shard', str(root), 'lw', 's00001', 'list', '5', '0', str(self.bin), '--',
                            '/bin/echo', 'hello'], capture_output=True, timeout=60)
        self.assertIn(b'SHARD-END rc=0', p.stdout)
        p = subprocess.run(['/bin/bash', ps, 'logwin', str(root), 'lw', 's00001', 'process == "no-such-process-1223"'],
                           capture_output=True, timeout=300)
        out = p.stdout.decode(errors='replace')
        self.assertIn('LOGWIN-END', out)
        self.assertNotIn('Failed conversion', out)
        self.assertNotIn('PADSIDE-ERROR', out)

    def test_percase_big_output(self):
        """a case over the 64 KB per-case cap keeps its last lines (the result); output without a final newline does not
        swallow the END marker; every case is recorded once"""
        names = ['Fake.BigSkip1', 'Fake.PassNoNL1', 'Fake.BigFail1', 'Fake.Pass1', 'Fake.BigPass1']
        (self.bin / 'big.tsv').write_text(''.join(f'{c}\t--one {c}\n' for c in names))
        spec = {'name': 'fake-big', 'kind': 'percase', 'bundle': 'fake', 'program': 'fake_suite', 'list_file': 'big.tsv',
                'shard_size': 5, 'case_timeout': 5}
        sp = self.tmp / 'big.json'
        sp.write_text(json.dumps(spec))
        d = self.tmp / 'big'
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin', check=0)
        r = {k: v['status'] for k, v in self.results(d).items()}
        self.assertEqual(r, {'Fake.BigSkip1': 'skip', 'Fake.PassNoNL1': 'pass', 'Fake.BigFail1': 'fail', 'Fake.Pass1': 'pass',
                             'Fake.BigPass1': 'pass'})
        sh = sorted((d / 'shards').iterdir())[0]
        self.assertEqual([f.name for f in sh.iterdir() if f.name.startswith('._')], [], 'no AppleDouble members in the fetch')
        out = (sh / f'{sh.name}.out').read_text()
        self.assertEqual(out.count('@@TRUNCATED'), 3)
        self.assertEqual(len([ln for ln in out.splitlines() if ln.startswith('@@END ')]), len(names))
        glued = 'Testing glCal@@END spec@x y rc=1 wd=none'   # what the older padside wrote
        res, cur, _ = cf.parse_percase_run('@@CASE spec@x y\n' + glued + '\n', {})
        self.assertEqual((res['spec@x y']['status'], cur), ('fail', None))

    def test_matrix_pixels(self):
        spec = {'name': 'fake-matrix', 'kind': 'matrix', 'bundle': 'fake', 'program': 'fake_suite',
                'list_args': ['--matrix-list'], 'run_args': ['--matrix', '__CASEFILE__', '__SHARDDIR__'],
                'shard_size': 3, 'case_timeout': 2}
        sp = self.tmp / 'matrix.json'
        sp.write_text(json.dumps(spec))
        env = {'FAKE_CASES': 'm.Pass1,m.PadPixel1,m.PadNoise1,m.Crash1,m.Pass2'}
        o, d = self.tmp / 'mo', self.tmp / 'md'
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', o, '--bin-root', self.tmp / 'bin', env=env, check=0)
        self.cli('run', '--suite', sp, '--target', 'mac', '--run-dir', d, '--bin-root', self.tmp / 'bin', '--env', 'FAKE_ROLE=pad',
                 env=env, check=0)
        self.assertEqual(self.results(d)['m.Crash1']['status'], 'crash')
        self.cli('report', '--oracle', o, '--run', d, check=3)
        rep = json.loads((d / 'report' / 'report.json').read_text())
        self.assertEqual([(g['cls'], g['first']) for g in rep['groups']], [('pixel', 'm.PadPixel1')])

    def test_param_index_keys(self):
        """Dawn cuts a long parameter name at a point that depends on the adapter name's length and appends __<gtest index>:
        both sides key a parameterized case by its first N (60 here) normalized parameter characters and its list index."""
        long = '_'.join(f'Toggle{i}' for i in range(40))
        def side(adapter, cut):
            names = ['T.A/Metal_' + adapter, 'T.B/Metal_' + adapter + '_' + long + '_x', 'T.B/Metal_' + adapter + '_' + long + '_y',
                     'T.C']
            return [n if len(n) <= cut else n[:cut] + f'__{names.index(n) - 1}' for n in names]
        spec = {'name': 'd', 'kind': 'gtest', 'bundle': 'b', 'program': 'p', 'normalize': [['/Metal_(Apple_M5_Pro|Pad_GPU)', '/Metal_GPU']],
                'param_index': 60, 'adapter_from_list': '(?m)^ - "([^"]+)" - '}
        mac, pad = side('Apple_M5_Pro', 200), side('Pad_GPU', 190)
        self.assertNotEqual(mac[1:3], pad[1:3])
        keys = []
        for names in (mac, pad):
            s = cf.Suite(spec)
            s.learn_order(names)
            keys.append([s.norm(n) for n in names])
        self.assertEqual(keys[0], keys[1])
        self.assertEqual(len(set(keys[0])), 4)
        self.assertEqual(keys[0][0], 'T.A/Metal_GPU#0')
        self.assertEqual(keys[0][3], 'T.C')
        # report: the two run directories hold the names as each side ran them; ids are re-made from the run's own spec
        root = self.tmp / 'param-index'
        for tag, names, st in (('oracle', mac, 'pass'), ('dev', pad, 'fail')):
            d = root / tag
            d.mkdir(parents=True)
            (d / 'list-actual.txt').write_text('\n'.join(names) + '\n')
            (d / 'run.json').write_text(json.dumps({'suite_spec': spec}))
            (d / 'results.jsonl').write_text(''.join(json.dumps({'actual': n, 'case': n, 'shard': 's00001', 'ms': 1, 'detail': '',
                                                                   'status': st if n == names[2] else 'pass'}) + '\n'
                                                       for n in names))
        self.cli('report', '--oracle', root / 'oracle', '--run', root / 'dev', check=3)
        rep = json.loads((root / 'dev' / 'report' / 'report.json').read_text())
        self.assertEqual(rep['counts'], {'same': 3, 'regress': 1})


class Parsers(unittest.TestCase):
    def test_gtest_skip_marker(self):
        out = ('[ RUN      ] dEQP-GLES2.a.wide\nNot supported! Support for line width 5 is required.\n'
               '[       OK ] dEQP-GLES2.a.wide (0 ms)\n[ RUN      ] dEQP-GLES2.a.thin\n[       OK ] dEQP-GLES2.a.thin (4 ms)\n')
        res, _, _ = cf.parse_gtest_run(out, cf.re.compile(r'^Not supported!'))
        self.assertEqual({k: v['status'] for k, v in res.items()}, {'dEQP-GLES2.a.wide': 'skip', 'dEQP-GLES2.a.thin': 'pass'})

    def test_percase_names_with_spaces(self):
        out = ('@@CASE spec@fcc@read blit rb\nPIGLIT: {"result": "fail" }\n@@END spec@fcc@read blit rb rc=1 wd=none\n'
               '@@CASE spec@x\n@@END spec@x rc=0 wd=none\n')
        res, cur, _ = cf.parse_percase_run(out, {})
        self.assertEqual({k: v['status'] for k, v in res.items()}, {'spec@fcc@read blit rb': 'fail', 'spec@x': 'pass'})
        self.assertIsNone(cur)
        self.assertEqual(cf.Suite({'name': 'p', 'kind': 'percase', 'bundle': 'b', 'program': 'p', 'group_depth': 2}).group(
            'spec@arb_x@test a'), 'spec.arb_x')

    def test_gtest_list_angle(self):
        text = ('Using test config with:\n  mac\n  metal\ndEQP-GLES2.\n  functional.a.b\n  DISABLED_functional.c\n'
                'Suite/P.\n  T/0  # GetParam() = x\n  2DArray/ES3_Metal\n  0 - info line\n')
        self.assertEqual(cf.parse_gtest_list(text), ['dEQP-GLES2.functional.a.b', 'Suite/P.T/0', 'Suite/P.2DArray/ES3_Metal'])

    def test_gtest_param_failed(self):
        out = ('[ RUN      ] A.B/Metal_X_TileDim_32\nfoo.cpp:1: Failure\n'
               '[  FAILED  ] A.B/Metal_X_TileDim_32, where GetParam() = Metal X_TileDim_32 (94 ms)\n'
               '[ RUN      ] A.C/Metal_X\n[       OK ] A.C/Metal_X (3 ms)\n'
               '[ RUN      ] A.D/Metal_X\n[  SKIPPED ] A.D/Metal_X (0 ms)\n'
               '[==========] 3 tests from 1 test suite ran. (100 ms total)\n'
               '[  FAILED  ] A.B/Metal_X_TileDim_32, where GetParam() = Metal X_TileDim_32\n')
        res, cur, _ = cf.parse_gtest_run(out)
        self.assertIsNone(cur)
        self.assertEqual({k: (v['status'], v['ms']) for k, v in res.items()},
                         {'A.B/Metal_X_TileDim_32': ('fail', 94), 'A.C/Metal_X': ('pass', 3), 'A.D/Metal_X': ('skip', 0)})

    def test_qpa(self):
        qpa = ('#beginTestCaseResult dEQP-VK.a.b\n<Result StatusCode="Pass">Pass</Result>\n#endTestCaseResult\n'
               '#beginTestCaseResult dEQP-VK.a.c\n<Result StatusCode="NotSupported">Feature not supported: x</Result>\n'
               '#endTestCaseResult\n#beginTestCaseResult dEQP-VK.a.d\n#terminateTestCaseResult Timeout\n'
               '#beginTestCaseResult dEQP-VK.a.e\n<Text>half</Text>\n')
        res, cur, _ = cf.parse_qpa(qpa)
        self.assertEqual({k: v['status'] for k, v in res.items()}, {'dEQP-VK.a.b': 'pass', 'dEQP-VK.a.c': 'skip',
                                                                    'dEQP-VK.a.d': 'timeout'})
        self.assertEqual(cur, 'dEQP-VK.a.e')

    def test_deqp_stdout(self):
        out = "Test case 'dEQP-GLES2.x.y'..\n  Fail (Image comparison failed)\nTest case 'dEQP-GLES2.x.z'..\n"
        res, cur, _ = cf.parse_deqp_stdout(out)
        self.assertEqual(res['dEQP-GLES2.x.y']['status'], 'fail')
        self.assertEqual(cur, 'dEQP-GLES2.x.z')

    def test_counters_and_gui(self):
        c0 = cf.parse_counters('== machdep.piano_gpu_state\nlvl=3 smmu_faults=0 recoveries=1\n== machdep.piano_gpu_refusals\nabsent\n')
        c1 = cf.parse_counters('== machdep.piano_gpu_state\nlvl=5 smmu_faults=2 recoveries=1\n== machdep.piano_gpu_refusals\nabsent\n')
        d = cf.counter_delta(c0, c1)
        self.assertEqual(d, {'state.lvl': 2, 'state.smmu_faults': 2})
        self.assertEqual(cf.gpu_events(d), {'state.smmu_faults': 2})
        g0 = cf.parse_gui('ws=171 dock=4727 finder=4731 ws_ips=0')
        self.assertEqual(cf.gui_down(g0, cf.parse_gui('ws=171 dock=4727 finder=4731 ws_ips=0')), [])
        self.assertEqual(len(cf.gui_down(g0, cf.parse_gui('ws= dock=4727 finder=4731 ws_ips=1'))), 2)

    def test_driver_lines(self):
        log = ('2026-12-23 15:00:19.1 Df kernel.development[0:f6] (PianoA830) PianoA830: gpu clients 23 (peak 30, refused for '
               'want of a slot 0): 0:WindowServer 761M\n'
               '2026-12-23 15:00:19.2 Df kernel.development[0:f6] (PianoA830) PianoA830: gpu pt: tables 519/32833 refused tables 0\n'
               '2026-12-23 15:00:19.3 E  mtlmatrix[78871:3d05c] [com.unixnu.piano.direct:failure] direct-failure first '
               'reason=command_buffer_failed count=1\n'
               '2026-12-23 15:00:19.4 Df kernel.development[0:f6] (PianoA830) PianoA830: GPU fault at 0x1000 (smmu)\n')
        lines = cf.first_driver_lines(log)
        self.assertEqual(len(lines), 2, lines)   # the periodic statistics lines are not events
        self.assertIn('direct-failure', lines[0])
        self.assertIn('GPU fault', lines[1])
        # crash signatures group by the line without its process[pid:tid] and numbers
        self.assertEqual(cf.driver_key(lines[0]), cf.driver_key(lines[0].replace('78871:3d05c', '91742:448b9').replace('=1', '=2')))
        self.assertTrue(cf.driver_key(lines[0]).startswith('[com.unixnu.piano.direct:failure] direct-failure'))

    def test_classify(self):
        P, F, S, C, T = ({'status': s} for s in ('pass', 'fail', 'skip', 'crash', 'timeout'))
        self.assertEqual(cf.classify(P, F), 'regress')
        self.assertEqual(cf.classify(P, S), 'capability')
        self.assertEqual(cf.classify(S, F), 'overclaim')
        self.assertEqual(cf.classify(F, C), 'crash')
        self.assertEqual(cf.classify(P, T), 'timeout')
        self.assertEqual(cf.classify(F, P), 'device-better')
        self.assertEqual(cf.classify(None, P), 'absent-oracle')
        self.assertEqual(cf.classify(P, None), 'absent-device')


class Redirect(unittest.TestCase):
    """redirect_nam.dylib turns the load of an installed NativeAdrenoMetal into the candidate's, in one process only."""

    def test_redirect(self):
        tmp = Path(tempfile.mkdtemp(prefix='conformance-redirect-'))
        try:
            def lib(where, value, bundle='NativeAdrenoMetal6.bundle'):
                d = tmp / where / bundle / 'Contents' / 'MacOS'
                d.mkdir(parents=True)
                src = tmp / f'{where}.c'
                src.write_text(f'int who(void) {{ return {value}; }}\n')
                subprocess.run(['clang', '-dynamiclib', str(src), '-o', str(d / 'NativeAdrenoMetal')], check=True)
                return d / 'NativeAdrenoMetal'
            inst, cand = lib('installed', 1), lib('candidate', 2)
            prog = tmp / 'loader.c'
            prog.write_text('#include <dlfcn.h>\n#include <stdio.h>\nint main(int c, char **v) { void *h = dlopen(v[1], RTLD_NOW); '
                            'if (!h) return 9; int (*w)(void) = (int (*)(void))dlsym(h, "who"); printf("who=%d\\n", w()); return 0; }\n')
            subprocess.run(['clang', str(prog), '-o', str(tmp / 'loader')], check=True)
            flags = ['-fsanitize=address,undefined'] if os.environ.get('CONFORMANCE_SANITIZE') else []
            subprocess.run(['clang', '-dynamiclib', '-Wall', '-Wextra', '-Werror'] + flags +
                           [str(TOOL / 'redirect' / 'redirect_nam.c'), '-o', str(tmp / 'redirect_nam.dylib')], check=True)
            plain = subprocess.run([str(tmp / 'loader'), str(inst)], capture_output=True)
            self.assertIn(b'who=1', plain.stdout)
            env = dict(os.environ, DYLD_INSERT_LIBRARIES=str(tmp / 'redirect_nam.dylib'), PIANO_ALT_NAM_EXEC=str(cand))
            red = subprocess.run([str(tmp / 'loader'), str(inst)], capture_output=True, env=env)
            self.assertIn(b'who=2', red.stdout, red.stderr)
            self.assertIn(b'redirect_nam: ', red.stderr)
            for name, who in (('NativeAdrenoMetal.bundle', b'who=2'), ('NativeAdrenoMetal12.bundle', b'who=2'),
                              ('NativeAdrenoMetalX.bundle', b'who=3'), ('MyNativeAdrenoMetal6.bundle', b'who=3')):
                path = lib(name, 3, name)
                got = subprocess.run([str(tmp / 'loader'), str(path)], capture_output=True, env=env)
                self.assertIn(who, got.stdout, f'{name}: {got.stderr}')
            other = subprocess.run([str(tmp / 'loader'), str(tmp / 'candidate.c')], capture_output=True, env=env)
            self.assertEqual(other.returncode, 9, 'other paths pass through untouched')
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    unittest.main(verbosity=2)
