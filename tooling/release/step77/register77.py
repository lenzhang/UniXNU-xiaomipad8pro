#!/usr/bin/env python3
"""Register Step 3.6.77 in the Step 65/76 release tooling.

Usage: register77.py SUM76 SHA9 [--repo PATH] [--apply] [--no-commit]
Default is dry validation. --apply edits through .new+rename, runs release tests,
and commits unless --no-commit is present. No device is accessed.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

TESTS = ('test-compose-esp-firmware.py', 'test-derive-step36p16-installers.py', 'test-stage-step36p16-fresh.py')


def write(path, text):
    temp = path.with_name(path.name + '.new')
    temp.write_text(text)
    os.replace(temp, path)


def edit(path, pairs):
    text = path.read_text()
    for old, new, count in pairs:
        found = text.count(old)
        assert found == count, (str(path), old[:120], found, count)
        text = text.replace(old, new)
    write(path, text)


def git(repo, *args, check=True):
    return subprocess.run(['git', '-C', repo, *args], capture_output=True, text=True, check=check)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('sum76')
    parser.add_argument('sha9')
    parser.add_argument('--repo', type=Path, default=Path.home() / 'scratch/wt-s36p55')
    parser.add_argument('--apply', action='store_true')
    parser.add_argument('--no-commit', action='store_true')
    args = parser.parse_args()
    assert re.fullmatch(r'[0-9a-f]{64}', args.sum76), 'SUM76 must be the Step 76 staging SHA256SUMS digest'
    assert re.fullmatch(r'[0-9a-f]{9}', args.sha9), 'SHA9 must be the integrated Step 77 tip short SHA'
    repo = args.repo.resolve()
    R = repo / 'tooling/release'
    stage_text = (R / 'stage-step36p16.py').read_text()
    if re.search(r'^DIRECT_SOURCE_77\s*=', stage_text, re.M):
        print('Step 3.6.77 is already registered')
        return
    assert re.search(r'^DIRECT_SOURCE_76\s*=', stage_text, re.M), 'register Step 3.6.76 first'
    pred_old = '72: 71, 73: 72, 74: 73, 75: 74, 76: 75}'
    pred_new = '72: 71, 73: 72, 74: 73, 75: 74, 76: 75, 77: 76}'
    kc_old = '72: 65, 73: 65, 74: 65, 75: 65, 76: 65}.get(args.step, 17)'
    kc_new = '72: 65, 73: 65, 74: 65, 75: 65, 76: 65, 77: 77}.get(args.step, 17)'
    choices_old = '71, 72, 73, 74, 75, 76), default=16)'
    choices_new = '71, 72, 73, 74, 75, 76, 77), default=16)'
    step75_help = "'batch 1v 5f3167593), for Step 3.6.76')\n"
    step76_help = (step75_help +
        "    parser.add_argument('--step76', type=Path, help='verified Step 3.6.76 kit a unit runs (pad1\\'s installed S36p76), '\n"
        "                                                    'for Step 3.6.77')\n")
    direct_old = '72: DIRECT_SOURCE_72, 73: DIRECT_SOURCE_73, 74: DIRECT_SOURCE_74, 75: DIRECT_SOURCE_75, 76: DIRECT_SOURCE_76}'
    direct_new = direct_old[:-1] + ', 77: DIRECT_SOURCE_77}'
    anchors = ((R / 'compose-step36p16.py', (pred_old, kc_old, choices_old, step75_help)),
               (R / 'stage-step36p16.py', (pred_old, choices_old, step75_help, direct_old)),
               (R / 'derive-step36p16-installers.py', (pred_old,)))
    for path, needles in anchors:
        text = path.read_text()
        for needle in needles:
            assert text.count(needle) == 1, (path, needle[:100], text.count(needle))
    print(f'REGISTER77 {"APPLY" if args.apply else "DRY"} predecessor=76 KC=77 tip={args.sha9} repo={repo}')
    if not args.apply:
        return
    assert not git(repo, 'status', '--porcelain').stdout.strip(), 'release tree is dirty'
    try:
        compose = R / 'compose-step36p16.py'
        edit(compose, [(pred_old, pred_new, 1), (kc_old, kc_new, 1),
                       (choices_old, choices_new, 1), (step75_help, step76_help, 1)])
        text = compose.read_text()
        text, count = re.subn(r"(    '75': '[0-9a-f]{64}',[^\n]*\n)",
                              lambda m: m.group(1) + f"    '76': '{args.sum76}',   # S36p76 (pad1 installed, display batch 1w)\n",
                              text, count=1)
        assert count == 1, 'Step 75 stage sum not found'
        write(compose, text)
        edit(R / 'derive-step36p16-installers.py', [(pred_old, pred_new, 1)])
        stage = R / 'stage-step36p16.py'
        edit(stage, [(pred_old, pred_new, 1), (choices_old, choices_new, 1),
                     (step75_help, step76_help, 1), (direct_old, direct_new, 1)])
        block = (
            '# Step 3.6.77 (2026-12-19, "video-camera KC"): Step 76 userland + built-in camera package and a NEW\n'
            f'# audited beta1 KC at {args.sha9} with kPianoDpuYuvDefault=0 (KC map 77 -> 77, one-lane mode).\n'
            '# The camera-layer77.py pass replaces exactly nine camera rows after this stager and before compose.\n'
            '# pad1 over installed Step 3.6.76 (--predecessor-step 76 --step76).\n'
            "DIRECT_SOURCE_77 = 'PENDING'\n"
            "UNIFIED_EXECUTABLES[77] = {'pure-direct': 'PENDING'}\n"
            "DIRECT_DYLIBS[77] = 'PENDING'\n")
        text = stage.read_text()
        text, count = re.subn(r"(DIRECT_DYLIBS\[76\] = '[0-9a-fA-Z]+'\n)", lambda m: m.group(1) + block, text, count=1)
        assert count == 1, 'DIRECT_DYLIBS[76] not found'
        write(stage, text)
        edit(R / 'test-compose-esp-firmware.py', [
            ("""(['--step', '77'], "argument --step: invalid choice: '77'")""",
             """(['--step', '78'], "argument --step: invalid choice: '78'")""", 1),
            (kc_old, kc_new, 1),
            ("        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][76], COMPOSE['PREDECESSOR_STAGE_SUMS']['75']),",
             f"        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][77], COMPOSE['PREDECESSOR_STAGE_SUMS']['76']),\n"
             f"                         (76, '{args.sum76}'))\n"
             "        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][76], COMPOSE['PREDECESSOR_STAGE_SUMS']['75']),", 1),
        ])
        edit(R / 'test-derive-step36p16-installers.py', [
            (kc_old, kc_new, 1), (pred_old, pred_new, 1),
            ('        self.assertEqual(table[76], 75)', '        self.assertEqual(table[76], 75)\n        self.assertEqual(table[77], 76)', 1),
        ])
        edit(R / 'test-stage-step36p16-fresh.py', [
            ("""(('--step', '77', '--step24', 'x'), "argument --step: invalid choice: '77' (choose from""",
             """(('--step', '78', '--step24', 'x'), "argument --step: invalid choice: '78' (choose from""", 1),
            ("'70', '71', '72', '73', '74', '75', '76')\"),", "'70', '71', '72', '73', '74', '75', '76', '77')\"),", 1),
            (direct_old, direct_new, 1),
            ('    def test_step_76_is_userland_over_installed_step_75(self):',
             '    def test_step_77_is_kc_and_camera_over_installed_step_76(self):\n'
             '        self.assertEqual(G[\'INSTALLED_PREDECESSOR\'][77], 76)\n'
             '        self.assertIn(77, G[\'UNIFIED_EXECUTABLES\'])\n'
             '        self.assertIn(77, G[\'DIRECT_DYLIBS\'])\n'
             '        result = self.run_stager(\'--step\', \'77\')\n'
             '        self.assertEqual(result.returncode, 2, result.stderr)\n'
             '        self.assertIn(\'--step76 is required only for Step 3.6.77\', result.stderr)\n\n'
             '    def test_step_76_is_userland_over_installed_step_75(self):', 1),
        ])
        env = {**os.environ, 'PIANO_TEST_NO_REAL_DEVICE': '1'}
        for test in TESTS:
            result = subprocess.run([sys.executable, R / test], cwd=repo, env=env, capture_output=True, text=True)
            if result.returncode:
                sys.stderr.write(f'FAIL {test}:\n{result.stdout}\n{result.stderr}\n')
                raise RuntimeError(test)
            lines = [line for line in (result.stderr + '\n' + result.stdout).splitlines() if line.strip()]
            print('ok', test, lines[-1] if lines else 'PASS')
        if args.no_commit:
            print('REGISTER77 applied without commit')
            return
        git(repo, 'add', '-A', 'tooling/release')
        scan = subprocess.run([sys.executable, repo / 'scripts/ci/privacy-scan.py', '--staged'], cwd=repo,
                              capture_output=True, text=True)
        if scan.returncode:
            sys.stderr.write(scan.stdout + scan.stderr)
            raise RuntimeError('privacy scan')
        git(repo, 'commit', '-q', '-m',
            'release: register Step 3.6.77 (video-camera KC over installed 76; KC map 77 -> 77; --step76)',
            '-m', 'Co-Authored-By: Claude Code <noreply@anthropic.com>')
        print('REGISTER77 COMMIT', git(repo, 'log', '--oneline', '-1').stdout.strip())
    except Exception:
        git(repo, 'reset', '-q', '--', 'tooling/release', check=False)
        git(repo, 'checkout', '-q', '--', 'tooling/release', check=False)
        raise


if __name__ == '__main__':
    main()
