# SPDX-License-Identifier: GPL-2.0-or-later
"""Resolve a staged k273 XNU tree, or stage the needed files from the pinned local mirror."""
import hashlib
import importlib
import os
from pathlib import Path
import pwd
import subprocess
import sys

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]


def _user_home():
    # self-tests.py runs with an empty HOME and strips PIANO_*/K27_* variables;
    # the passwd entry still locates the build host's documented local inputs.
    try:
        return Path(pwd.getpwuid(os.getuid()).pw_dir)
    except KeyError:
        return Path.home()


def _k27_source():
    kernel_dir = str(REPO / 'tooling/kernel')
    if kernel_dir not in sys.path:
        sys.path.insert(0, kernel_dir)
    return importlib.import_module('k27-source')


def _find_baseline_dir(pin, user_home):
    candidates = []
    if env_dir := os.environ.get('K27_BASELINE_DIR'):
        candidates.append(Path(env_dir))
    if tree := os.environ.get('PIANO_K27_TREE'):
        candidates.append(Path(tree) / 'patches/xnu-12377')
    candidates.extend([
        user_home / 'piano-build/inputs/k27-tree/patches/xnu-12377',
        user_home / 'scratch/sleep-selfwake-baseline',
    ])
    for candidate in candidates:
        if candidate.is_dir() and all((candidate / row['path']).is_file() for row in pin['upstream']):
            return candidate
    return None


def _find_xnu_mirror(commit, user_home):
    candidates = []
    if env_repo := os.environ.get('K27_SOURCE_REPO'):
        candidates.append(Path(env_repo))
    candidates.append(user_home / 'scratch/mirrors/xnu')
    for candidate in candidates:
        if not candidate.is_dir():
            continue
        probe = subprocess.run(['git', '-C', str(candidate), 'cat-file', '-e', f'{commit}^{{commit}}'], env=GIT_ENV,
                               capture_output=True)
        if probe.returncode == 0:
            return candidate
    return None


def _stage_subset(scratch, needed, user_home):
    k27s = _k27_source()
    inp = k27s.inputs
    commit = inp.source_pins()['xnu']['commit']
    pin = inp.baseline_pin()
    mirror = _find_xnu_mirror(commit, user_home)
    baseline = _find_baseline_dir(pin, user_home)
    if not mirror or not baseline:
        return None
    plan = k27s.patch_plan(None, 'k273', 'native-wc-options', 66)
    xnu = Path(scratch) / 'xnu'
    xnu.mkdir(parents=True, exist_ok=True)
    needed_set = set(needed)
    for rel in sorted(needed_set):
        res = subprocess.run(['git', '-C', str(mirror), 'show', f'{commit}:{rel}'], env=GIT_ENV, capture_output=True)
        if res.returncode == 0:
            dest = xnu / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(res.stdout)
    for entry in plan:
        if entry['path'].startswith(('armdtplatform/', 'armcpu/')):
            continue
        group, name = entry['path'].split('/')
        src = baseline / name if group == 'baseline' else REPO / 'patches' / entry['path']
        data = src.read_bytes()
        if hashlib.sha256(data).hexdigest() != entry['sha256']:
            raise ValueError(f'{entry["path"]}: patch SHA-256 differs from the plan')
        touched = [rel for rel in needed_set if f' b/{rel}\n'.encode() in data]
        if not touched:
            continue
        cmd = ['git', '--git-dir=/dev/null', 'apply', '--no-index', '--whitespace=nowarn']
        for rel in sorted(touched):
            cmd.append(f'--include={rel}')
        res = subprocess.run(cmd, env=GIT_ENV, cwd=xnu, input=data, capture_output=True)
        if res.returncode != 0:
            raise ValueError(f'{entry["path"]}: patch does not apply to subset: {res.stderr.decode().strip()}')
    return xnu


def resolve_xnu(cli_xnu, needed, scratch):
    """Return a Path to a staged k273 XNU tree, or None if no local XNU input exists."""
    if cli_xnu is not None:
        return Path(cli_xnu).resolve(strict=True)
    candidates = []
    if env_xnu := os.environ.get('PIANO_K27_XNU'):
        candidates.append(Path(env_xnu))
    if build_root := os.environ.get('K27_BUILD_ROOT'):
        candidates.append(Path(build_root) / 'k273-native-wc-options-0066/xnu')
    candidates.append(REPO / 'out/kernel-build/k273-native-wc-options-0066/xnu')
    if tree := os.environ.get('PIANO_K27_TREE'):
        candidate = Path(tree) / 'out/k27/xnu'
        if (candidate / '.git/piano-source.json').is_file():
            candidates.append(candidate)
    for candidate in candidates:
        if candidate.is_dir() and all((candidate / rel).is_file() for rel in needed):
            return candidate.resolve(strict=True)
    return _stage_subset(scratch, needed, _user_home())
