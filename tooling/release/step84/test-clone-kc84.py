#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for the Step 84 KC path gate.

The gate admits a tip only when every changed KC-relevant path is in the Step 84 scope. The host test runner
tooling/k27/run-a830-host-tests.py is scope-only (no KC build step reads it) and must pass without KC84_KERNEL.
The k27 0171 patch and PianoDwc3 builder change the kernel/kext pair a KC links: they stay conditional on
KC84_KERNEL, which replaces the pinned K-beta1 with a kernel built at the same tip."""
import importlib.util
import os
import subprocess
import tempfile
from pathlib import Path

CLONE = Path(__file__).resolve().parent / 'clone-kc84.py'
GIT = ['git', '-c', 'user.name=test', '-c', 'user.email=test@example.invalid', '-c', 'commit.gpgsign=false']
OLD_PATTERN = 'package/NativeGopDisplay/*|package/PianoDpu/*|package/include/*|\\'


def load():
    spec = importlib.util.spec_from_file_location('clone_kc84', CLONE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def commit(repo, files, message):
    for name, data in files.items():
        path = repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(data)
    subprocess.run([*GIT, '-C', repo, 'add', '-A'], check=True)
    subprocess.run([*GIT, '-C', repo, 'commit', '-q', '-m', message], check=True)
    return subprocess.check_output([*GIT, '-C', repo, 'rev-parse', 'HEAD'], text=True).strip()


def main():
    clone = load()
    with tempfile.TemporaryDirectory(prefix='test-clone-kc84-') as td:
        repo = Path(td) / 'repo'
        repo.mkdir()
        subprocess.run([*GIT, '-C', repo, 'init', '-q'], check=True)
        base = commit(repo, {'README.md': 'base\n'}, 'base')
        clone.BASE = base
        saved = os.environ.pop('KC84_KERNEL', None)
        saved_sha = os.environ.pop('KC84_KERNEL_SHA256', None)
        try:
            # Host-only runner: a stale scope list refused it; it is now admitted without a rebuilt kernel.
            runner = commit(repo, {'tooling/k27/run-a830-host-tests.py': '#!/usr/bin/env python3\n'}, 'host runner')
            assert clone.check_diff(repo, runner) == ['tooling/k27/run-a830-host-tests.py']
            assert 'tooling/k27/run-a830-host-tests.py|' in clone.transformed(OLD_PATTERN)
            renderer = commit(repo, {'tooling/k27/render-native-kexts.py': '#!/usr/bin/env python3\n'}, 'shared renderer')
            assert set(clone.check_diff(repo, renderer)) == {
                'tooling/k27/run-a830-host-tests.py', 'tooling/k27/render-native-kexts.py'}
            assert 'tooling/k27/render-native-kexts.py|' in clone.transformed(OLD_PATTERN)

            # Kernel-path changes are refused until KC84_KERNEL supplies the rebuilt kernel, and admitted then.
            kernel = commit(repo, {
                'patches/k27/0171-k27-piano-usb-console-log-wake.patch': 'patch\n',
                'tooling/k27/build-native-piano-dwc3.sh': '#!/bin/sh\n'}, 'kernel paths')
            try:
                clone.check_diff(repo, kernel)
                raise AssertionError('kernel paths passed without KC84_KERNEL')
            except SystemExit as error:
                message = str(error)
                assert '0171-k27-piano-usb-console-log-wake.patch' in message, message
                assert 'tooling/k27/build-native-piano-dwc3.sh' in message, message
            pattern = clone.transformed(OLD_PATTERN)
            assert '0171-k27-piano-usb-console-log-wake.patch' not in pattern, pattern
            os.environ['KC84_KERNEL'] = '/tmp/kernel'
            assert sorted(clone.check_diff(repo, kernel)) == sorted([
                'patches/k27/0171-k27-piano-usb-console-log-wake.patch',
                'tooling/k27/build-native-piano-dwc3.sh',
                'tooling/k27/render-native-kexts.py',
                'tooling/k27/run-a830-host-tests.py'])
            pattern = clone.transformed(OLD_PATTERN)
            assert 'patches/k27/0171-k27-piano-usb-console-log-wake.patch|' in pattern, pattern
            assert 'tooling/k27/build-native-piano-dwc3.sh|' in pattern, pattern
            assert 'tooling/k27/run-a830-host-tests.py|' in pattern, pattern

            # Step 93 merges 9 / 10: the descriptor-rendering builders and the PianoKeyboard cover binding pass both gates.
            step93 = ['tooling/k27/build-gfx-test-images.sh', 'tooling/k27/build-native-piano-ir.sh',
                      'tooling/k27/build-native-soft-gpu.sh', 'tooling/k27/build-native-piano-keyboard.sh',
                      'tooling/k27/kext/PianoKeyboard.json', 'tooling/k27/check-cover-trackpad-class.py',
                      'tooling/k27/check-kext-header-linkage.py',
                      'package/PianoAuto/daemon/install-piano-rotated.sh']
            merged = commit(repo, {name: 'x\n' for name in [*step93, 'package/PianoKeyboard/tests/cover_mt_host.cpp']}, 'step 93')
            assert set(step93) <= set(clone.check_diff(repo, merged))
            pattern = clone.transformed(OLD_PATTERN)
            assert all(name + '|' in pattern for name in [*step93, 'package/PianoKeyboard/*']), pattern

            # The build probes' helper and the builders that source it pass both gates.
            probes = ['tooling/k27/probe.sh', 'tooling/k27/probe-symbols.py', 'tooling/k27/build-native-ufs.sh',
                      'tooling/k27/build-native-gop-display.sh', 'tooling/k27/build-native-piano-dp.sh',
                      'tooling/k27/build-native-piano-torch.sh', 'tooling/k27/build-native-piano-usbhost.sh',
                      'tooling/k273/prepare-k27-tree.sh', 'tooling/k27/build-native-piano-sensors.sh',
                      'tooling/k27/build-native-piano-wifi.sh', 'tooling/k27/check-driver-memory.py',
                      'tooling/k27/check-mipps-packaging.sh', 'tooling/k27/k27_tree.py', 'tooling/k27/prepare-kext-sdk.py']
            merged = commit(repo, {name: 'x\n' for name in probes}, 'build probes')
            assert set(probes) <= set(clone.check_diff(repo, merged))
            pattern = clone.transformed(OLD_PATTERN)
            assert all(name + '|' in pattern for name in probes), pattern

            # A path outside the scope is still refused even with a rebuilt kernel.
            other = commit(repo, {'tooling/k27/unrelated-tool.py': '#\n'}, 'unrelated')
            try:
                clone.check_diff(repo, other)
                raise AssertionError('unrelated path passed')
            except SystemExit as error:
                assert 'tooling/k27/unrelated-tool.py' in str(error), str(error)
        finally:
            os.environ.pop('KC84_KERNEL', None)
            os.environ.pop('KC84_KERNEL_SHA256', None)
            if saved is not None:
                os.environ['KC84_KERNEL'] = saved
            if saved_sha is not None:
                os.environ['KC84_KERNEL_SHA256'] = saved_sha
    # KC84_ABI_NAM replaces the bundle path of the audit template, which keeps the old folder name.
    line = 'step a830-abi --nam "/Volumes/extssd2tb/scratch/s36p29-staging/direct-metal-m207-gmem/hybrid/NativeAdrenoMetal.bundle"'
    saved = os.environ.get('KC84_ABI_NAM')
    os.environ['KC84_ABI_NAM'] = '/ref/NativeAdrenoMetal6.bundle'
    try:
        assert clone.transformed(line) == 'step a830-abi --nam "/ref/NativeAdrenoMetal6.bundle"', clone.transformed(line)
    finally:
        os.environ.pop('KC84_ABI_NAM')
        if saved is not None:
            os.environ['KC84_ABI_NAM'] = saved
    print('test-clone-kc84: host runner admitted; 0171 + dwc3 conditional on KC84_KERNEL; other paths refused')


if __name__ == '__main__':
    main()
