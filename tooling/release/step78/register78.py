#!/usr/bin/env python3
"""Register Step 3.6.78 ("package": pad1 installed Step 3.6.77 + new Metal userland Pure+Direct and the
tip's userland units; Step 3.6.78's own audited beta1 KC, KC map 78 -> 78, one-lane mode, predecessor 77 -> --step77)
in the release tree (default $HOME/scratch/wt-s36p55), run the three release host tests and privacy scan,
and commit there. Step 77 must already be registered; the landed 78 source branch contains 77.

Derived from rc1/register77.py as it is on disk (2026-12-19). Step 77 last added --step76 for Step 3.6.77, so this
one adds --step77 for Step 3.6.78.

Usage: register78.py SUM77 SHA9 [--repo PATH] [--no-commit]
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

TESTS = (
    'test-compose-esp-firmware.py',
    'test-derive-step36p16-installers.py',
    'test-stage-step36p16-fresh.py',
)

STEP77_TIP = 'c44799140'   # Step 3.6.77 (package), the tip the sealed 77 kit was built from


def edit(path: Path, pairs):
    text = path.read_text()
    for old, new, cnt in pairs:
        n = text.count(old)
        assert n == cnt, (str(path), old[:110], n, cnt)
        text = text.replace(old, new)
    path.write_text(text)


def git(repo: Path, *args, check=True):
    return subprocess.run(
        ['git', '-C', str(repo), *args],
        capture_output=True,
        text=True,
        check=check,
    )


def revert_release(repo: Path):
    git(repo, 'reset', '-q', '--', 'tooling/release', check=False)
    git(repo, 'checkout', '-q', '--', 'tooling/release', check=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('sum77', help='64-hex EXPECTED_STAGE_SUM of installed Step 3.6.77')
    parser.add_argument('sha9', help='9-hex short SHA of the Step 3.6.78 Metal userland producer commit')
    parser.add_argument('--repo', type=Path, default=Path.home() / 'scratch/wt-s36p55',
                        help='release worktree to edit and commit in (default: $HOME/scratch/wt-s36p55)')
    parser.add_argument('--no-commit', action='store_true',
                        help='apply edits and run tests without committing')
    args = parser.parse_args()

    sum77, sha9 = args.sum77, args.sha9
    assert re.fullmatch(r'[0-9a-f]{64}', sum77), f'bad sum77: {sum77!r}'
    assert re.fullmatch(r'[0-9a-f]{9}', sha9), f'bad sha9: {sha9!r}'

    repo = args.repo.resolve()
    R = repo / 'tooling/release'
    stage_p = R / 'stage-step36p16.py'
    assert stage_p.is_file(), f'not a release tree: {repo}'

    stage_text = stage_p.read_text()
    if re.search(r'^DIRECT_SOURCE_78\s*=', stage_text, re.M):
        print(f'Step 3.6.78 already registered in {repo}')
        return
    assert re.search(r'^DIRECT_SOURCE_77\s*=', stage_text, re.M), 'register Step 3.6.77 before Step 3.6.78'

    status = git(repo, 'status', '--porcelain').stdout.strip()
    assert not status, f'release tree dirty: {repo}\n{status}'

    pred_old = '72: 71, 73: 72, 74: 73, 75: 74, 76: 75, 77: 76}'
    pred_new = '72: 71, 73: 72, 74: 73, 75: 74, 76: 75, 77: 76, 78: 77}'
    kcmap_old = '72: 65, 73: 65, 74: 65, 75: 65, 76: 65, 77: 65}.get(args.step, 17)'
    kcmap_new = '72: 65, 73: 65, 74: 65, 75: 65, 76: 65, 77: 65, 78: 78}.get(args.step, 17)'
    co, cn = '71, 72, 73, 74, 75, 76, 77), default=16)', '71, 72, 73, 74, 75, 76, 77, 78), default=16)'
    a76o = "'batch 1w 11c43bb08), for Step 3.6.77')\n"
    a76n = (
        a76o
        + "    parser.add_argument('--step77', type=Path, help='verified Step 3.6.77 kit a unit runs (pad1\\'s installed S36p77, display '\n"
        + f"                                                    'batch 1x {STEP77_TIP}), for Step 3.6.78')\n"
    )
    sum76_re = r"(    '76': '[0-9a-f]{64}',[^\n]*\n)"
    sum77_line = f"    '77': '{sum77}',   # S36p77 (pad1 installed, package {STEP77_TIP}, S36p65 KC reused)\n"
    D = '72: DIRECT_SOURCE_72, 73: DIRECT_SOURCE_73, 74: DIRECT_SOURCE_74, 75: DIRECT_SOURCE_75, 76: DIRECT_SOURCE_76, 77: DIRECT_SOURCE_77}'
    DN = '72: DIRECT_SOURCE_72, 73: DIRECT_SOURCE_73, 74: DIRECT_SOURCE_74, 75: DIRECT_SOURCE_75, 76: DIRECT_SOURCE_76, 77: DIRECT_SOURCE_77, 78: DIRECT_SOURCE_78}'
    comp77 = "        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][77], COMPOSE['PREDECESSOR_STAGE_SUMS']['76']),"

    try:
        # 1. compose-step36p16.py: Step 3.6.78 (predecessor 77, KC map 78 -> 78, one-lane mode & stale-26C60-pin fix preserved)
        compose_p = R / 'compose-step36p16.py'
        compose_src = compose_p.read_text()
        assert ("if 'kc_26c60_sha256' not in new_kernels:" in compose_src
                and "for name in ('kc_26c60_sha256', 'kernel_26c60'):" in compose_src
                and "pins.pop(name, None)" in compose_src), (
            'stale-26C60-pin fix missing in compose-step36p16.py'
        )
        edit(compose_p, [
            (kcmap_old, kcmap_new, 1),
            (pred_old, pred_new, 1),
            (co, cn, 1),
            (a76o, a76n, 1),
        ])
        cs = compose_p.read_text()
        cs, n = re.subn(sum76_re, lambda m: m.group(1) + sum77_line, cs, count=1)
        assert n == 1, 'sum76 line not found in compose-step36p16.py'
        compose_p.write_text(cs)

        # 2. derive-step36p16-installers.py: Step 3.6.78 (predecessor 77; one-lane mode already present)
        derive_p = R / 'derive-step36p16-installers.py'
        edit(derive_p, [
            (pred_old, pred_new, 1),
        ])

        # 3. stage-step36p16.py: Step 3.6.78 (predecessor 77, new Pure + rebuilt Direct userland, the tip's userland units)
        edit(stage_p, [
            (pred_old, pred_new, 1),
            (co, cn, 1),
            (a76o, a76n, 1),
            (D, DN, 1),
        ])
        ss = stage_p.read_text()
        step78_block = (
            '# Step 3.6.78 (2026-12-19, "package"): pad1 installed Step 3.6.77 + new Metal userland (Pure + Direct)\n'
            f'# from {sha9}: the Direct device answers the proven GPU families again (Apple1..Apple5 NO, Mac2 kept) and an\n'
            "# unknown texture usage as the system does (Core Image's Photo Booth destination). The kit carries the tip's\n"
            "# userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes against the tip).\n"
            "# Uses Step 3.6.78's own audited beta1 KC kit (KC map 78 -> 78, one-lane mode; K-beta1.macho\n"
            "# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.77 (--predecessor-step 77 --step77).\n"
            "DIRECT_SOURCE_78 = 'PENDING'\n"
            "UNIFIED_EXECUTABLES[78] = {'pure-direct': 'PENDING'}\n"
            "DIRECT_DYLIBS[78] = 'PENDING'\n"
        )
        ss, n = re.subn(
            r"(DIRECT_DYLIBS\[77\] = '[0-9a-fA-F]+'\n)",
            lambda m: m.group(1) + step78_block,
            ss,
            count=1,
        )
        assert n == 1, 'DIRECT_DYLIBS[77] not found in stage-step36p16.py'
        stage_p.write_text(ss)

        # 4. Release host tests
        edit(R / 'test-compose-esp-firmware.py', [
            ("""(['--step', '78'], "argument --step: invalid choice: '78'")""",
             """(['--step', '79'], "argument --step: invalid choice: '79'")""", 1),
            (kcmap_old, kcmap_new, 1),
            (comp77,
             "        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][78], COMPOSE['PREDECESSOR_STAGE_SUMS']['77']),\n"
             f"                         (77, '{sum77}'))\n"
             "        self.assertIn(\"if 'kc_26c60_sha256' not in new_kernels:\", compose)\n"
             "        self.assertIn(\"for name in ('kc_26c60_sha256', 'kernel_26c60'):\", compose)\n"
             "        self.assertIn(\"pins.pop(name, None)\", compose)\n"
             + comp77, 1),
        ])
        edit(R / 'test-derive-step36p16-installers.py', [
            (kcmap_old, kcmap_new, 1),
            (pred_old, pred_new, 1),
            ("        self.assertEqual(table[77], 76)",
             "        self.assertEqual(table[77], 76)\n        self.assertEqual(table[78], 77)", 1),
        ])
        edit(R / 'test-stage-step36p16-fresh.py', [
            ("""(('--step', '78', '--step24', 'x'), "argument --step: invalid choice: '78' (choose from""",
             """(('--step', '79', '--step24', 'x'), "argument --step: invalid choice: '79' (choose from""", 1),
            ("'70', '71', '72', '73', '74', '75', '76', '77')\"),", "'70', '71', '72', '73', '74', '75', '76', '77', '78')\"),", 1),
            (D, DN, 1),
            ("    def test_step_77_is_userland_over_installed_step_76(self):",
             "    def test_step_78_is_userland_over_installed_step_77(self):\n"
             "        # Step 3.6.78 (package): rebuilt Direct userland and the tip's userland units over pad1's\n"
             "        # installed Step 3.6.77 (KC map 78 -> 78).\n"
             "        self.assertEqual(G['INSTALLED_PREDECESSOR'][78], 77)\n"
             "        self.assertGreaterEqual(78, G['NO_VULKAN_STEP'])\n"
             "        self.assertIn(78, G['UNIFIED_EXECUTABLES'])\n"
             "        self.assertIn(78, G['DIRECT_DYLIBS'])\n"
             "        result = self.run_stager('--step', '78')\n"
             "        self.assertEqual(result.returncode, 2, result.stderr)\n"
             "        self.assertIn('--step77 is required only for Step 3.6.78', result.stderr)\n\n"
             "    def test_step_77_is_userland_over_installed_step_76(self):", 1),
        ])

        # 5. Run the three release host tests
        env = {**os.environ, 'PIANO_TEST_NO_REAL_DEVICE': '1'}
        for test in TESTS:
            res = subprocess.run([sys.executable, str(R / test)], cwd=repo, env=env,
                                 capture_output=True, text=True)
            if res.returncode != 0:
                sys.stderr.write(f'FAIL {test}:\n{res.stdout}\n{res.stderr}\n')
                raise RuntimeError(f'release test failed: {test}')
            summary = [l for l in (res.stderr + '\n' + res.stdout).splitlines() if l.strip()]
            print(f'ok {test}: {summary[-1] if summary else "PASS"}')

        if args.no_commit:
            print(f'registered Step 3.6.78 in {repo} (--no-commit)')
            return

        # 6. Privacy scan + commit in the release tree
        git(repo, 'add', '-A', 'tooling/release')
        pscan = repo / 'scripts/ci/privacy-scan.py'
        if pscan.is_file():
            scan = subprocess.run([sys.executable, str(pscan), '--staged'], cwd=repo,
                                  capture_output=True, text=True)
            if scan.returncode != 0:
                sys.stderr.write(f'FAIL privacy-scan:\n{scan.stdout}\n{scan.stderr}\n')
                raise RuntimeError('privacy-scan --staged failed')
            out_lines = [l for l in scan.stdout.splitlines() if l.strip()]
            if out_lines:
                print(out_lines[-1])
        commit_msg = (
            'release: register Step 3.6.78 (package over installed 77; '
            'KC map 78 -> 78, beta1-only one-lane mode; --step77)'
        )
        git(repo, 'commit', '-q', '-m', commit_msg, '-m', 'Co-Authored-By: Claude Code <noreply@anthropic.com>')
        head = git(repo, 'log', '--oneline', '-1').stdout.strip()
        print(f'registered and committed Step 3.6.78 in {repo}: {head}')
    except Exception:
        revert_release(repo)
        raise


if __name__ == '__main__':
    main()
