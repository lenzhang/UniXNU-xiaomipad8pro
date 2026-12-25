# SPDX-License-Identifier: GPL-2.0-or-later
"""Native kext input discovery and integrity checks shared by shell and Python."""

import hashlib
import json
import os
from pathlib import Path
import subprocess

REPO = Path(__file__).resolve().parents[2]
SDK_NAME = 'k27-kext-sdk'
MANIFEST = SDK_NAME + '.json'
RECIPES = {'.cpp': 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json',
           '.c': 'bsd/DEVELOPMENT/bsd_init.o.json'}
CONFIG = 'DEVELOPMENT_ARM64_BCM2837'
PREPARE = 'Run python3 tooling/k27/prepare-kext-sdk.py --tree PATH or set PIANO_K27_SDK.'


def k27_tree():
    value = os.environ.get('PIANO_K27_TREE')
    if value and (tree := Path(value).expanduser()).is_dir():
        return tree.resolve()
    raise SystemExit(f'No kext SDK, K27_RECIPE_DIR or valid PIANO_K27_TREE. {PREPARE}')


def find_sdk(repo=REPO):
    if value := os.environ.get('PIANO_K27_SDK'):
        return Path(value).expanduser().resolve()
    local = repo / 'out' / SDK_NAME
    if local.is_dir():
        return local
    try:
        common = subprocess.check_output(['git', 'rev-parse', '--git-common-dir'], cwd=repo,
                                         stderr=subprocess.PIPE, text=True).strip()
    except (FileNotFoundError, subprocess.CalledProcessError) as error:
        if (repo / '.git').exists():   # a checkout: git failed, which is not "no shared SDK"
            raise SystemExit(f'Error: build probe "shared kext SDK" could not decide: {getattr(error, "stderr", "") or error}') from None
        return None
    shared = (repo / common).resolve().parent / 'out' / SDK_NAME
    return shared if shared.is_dir() else None


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def checksums(files):
    return ''.join(f'{files[name]}  {name}\n' for name in sorted(files))


def verify(sdk):
    manifest = sdk / MANIFEST
    data = json.loads(manifest.read_bytes())
    if not isinstance(data, dict) or data.get('schema') != 1 or not isinstance(data.get('files'), dict):
        raise ValueError(f'invalid {MANIFEST}')
    files = data['files']
    for recipe in RECIPES.values():
        if 'recipes/' + recipe not in files:
            raise ValueError(f'missing recipe {recipe}')
    # Unlisted headers could shadow a verified file earlier on the include path.
    actual = set()
    for path in sdk.rglob('*'):
        if path.is_symlink():
            raise ValueError(f'unexpected SDK symlink {path}')
        if path.is_file():
            actual.add(path.relative_to(sdk).as_posix())
    expected = set(files) | {MANIFEST, 'SHA256SUMS'}
    if actual != expected:
        raise ValueError(f'missing or unlisted SDK file {min(actual ^ expected)}')
    if (sdk / 'SHA256SUMS').read_text() != checksums({**files, MANIFEST: digest(manifest)}):
        raise ValueError('SHA256SUMS does not match the SDK manifest')
    for name, sha in files.items():
        if digest(sdk / name) != sha:
            raise ValueError(f'SHA-256 mismatch for {name}')
    return data


def checked_sdk(sdk):
    try:
        return verify(sdk)
    except (OSError, ValueError) as e:
        raise SystemExit(f'Invalid kext SDK at {sdk}: {e}. {PREPARE}') from None


if __name__ == '__main__':
    # Shell entry point. Never eval shell assignments produced from file paths.
    sdk = find_sdk()
    if sdk and not (sdk / MANIFEST).is_file():
        raise SystemExit(f'Missing {sdk / MANIFEST}. {PREPARE}')
    print(sdk or '')
