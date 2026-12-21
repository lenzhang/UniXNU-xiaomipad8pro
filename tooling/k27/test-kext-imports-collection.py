#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Self-test wrapper: run the whole-collection kext import check when the object-build inputs are available.

The fixture tests in test-check-kext-imports.py need no SDK. This test builds every native kext's arm64e objects the way
tooling/k27/build-native-*.sh does and cross-checks the imports; when this checkout has no kext SDK or inputs it reports
SKIP (a runtime skip, not a pass).
"""
import importlib.util
import os
import subprocess
import sys
from pathlib import Path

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


def main():
    check = load('check_kext_imports', TOOL)
    tree = load('k27_tree', ROOT / 'tooling/k27/k27_tree.py')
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
    run = subprocess.run([sys.executable, str(TOOL), '--collection'], cwd=str(ROOT),
                         capture_output=True, text=True, check=False)
    sys.stdout.write(run.stdout)
    sys.stderr.write(run.stderr)
    return run.returncode


if __name__ == '__main__':
    sys.exit(main())
