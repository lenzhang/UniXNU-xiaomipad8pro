#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Self-test wrapper: run the whole-collection kext import check in a temporary copy of the checkout.

The fixture tests in test-check-kext-imports.py need no SDK. This test builds every native kext's arm64e objects the way
tooling/k27/build-native-*.sh does, into a throwaway copy of the checkout (the live out/native-kexts is never touched),
and cross-checks the imports; when this checkout has no kext SDK or inputs it reports SKIP (a runtime skip, not a pass).
"""
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / 'tooling/k27/check-kext-imports.py'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def skip(reason):
    print(f'SKIP: {reason}')
    raise SystemExit(0)


def copy_checkout(src, dst, extra):
    """The tracked tree plus the untracked build inputs; extra is [(source, destination under dst)]."""
    names = subprocess.check_output(['git', '-C', str(src), 'ls-files', '-z'], env=GIT_ENV).decode().split('\0')
    for name in filter(None, names):
        path = src / name
        if path.is_file():
            target = dst / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, target)
    for source, relative in extra:
        if source.is_dir():
            shutil.copytree(source, dst / relative, dirs_exist_ok=True)


def main():
    check = load('check_kext_imports', TOOL)
    tree = load('k27_tree', ROOT / 'tooling/k27/k27_tree.py')
    # Both SDK and shared checkout discovery run Git inside the imported helpers.
    with patch.dict(os.environ, GIT_ENV, clear=True):
        sdk = tree.find_sdk(ROOT)
        if not sdk:
            skip('no k27 kext SDK (out/k27-kext-sdk)')
        try:
            tree.checked_sdk(sdk)
        except SystemExit as error:
            skip(str(error))
        common = check.common_checkout(ROOT)
    shared = check.prepare_shared(ROOT, common)
    missing = [name for name in ('kc', 'dtb', 'research', 'firmware') if not shared.get(name)]
    if missing:
        skip('object build inputs missing: ' + ', '.join(missing))
    private = ROOT / 'private/audio'
    if not private.is_dir() and common:
        private = common / 'private/audio'
    audio_files = ('spk-prot.bin', 'spk-re25.bin', 'mic-ns.bin', 'fluence_ef_module_fvxiii.so.1', 'vendor-dsp.tgz')
    if not private.is_dir() or not any((private / name).is_file() for name in audio_files):
        skip('no private/audio inputs (PianoAudio host files)')
    has_cache = (ROOT / 'out/k27/iomfb-abi').is_dir() or (
        common and (common / 'out/k27/iomfb-abi').is_dir())
    if not has_cache and not os.environ.get('IOMFB_ABI_REFERENCE_KC') and not (
            ROOT / 'out/inputs/k27/kc27.bin').is_file():
        # NativeGopDisplay's cached ABI header comes from a previous build or a reference KC.
        skip('no IOMobileFramebuffer ABI cache or reference KC')
    extra = [(base / 'private' / name, f'private/{name}')
             for base in (ROOT, common) if base for name in ('audio', 'charging')]
    cache = ROOT / 'out/k27/iomfb-abi'
    if not cache.is_dir() and common:
        cache = common / 'out/k27/iomfb-abi'
    extra.append((cache, 'out/k27/iomfb-abi'))
    with tempfile.TemporaryDirectory(prefix='kext-imports-selftest-') as temporary:
        dst = Path(temporary) / 'checkout'
        dst.mkdir()
        copy_checkout(ROOT, dst, extra)
        env = GIT_ENV.copy()
        env['PIANO_K27_SDK'] = str(sdk)
        env['KC_BASE'] = str(shared['kc'])
        env['K27_KC'] = str(shared['kc'])
        env['PIANO_DTB'] = str(shared['dtb'])
        env['UNIXNU_RESEARCH'] = str(shared['research'])
        env['PIANO_GPU_FW'] = str(shared['firmware']['root'])
        run = subprocess.run([sys.executable, str(TOOL), '--collection', '--repo', str(dst)],
                             cwd=str(dst), env=env, capture_output=True, text=True, check=False)
    sys.stdout.write(run.stdout)
    sys.stderr.write(run.stderr)
    return run.returncode


if __name__ == '__main__':
    sys.exit(main())