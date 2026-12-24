#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Relink isolated c179 Pure mutants and require the corresponding host assertion."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


here = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('prepared', type=Path, help='prepared Pure c179 directory')
parser.add_argument('dylib', type=Path, help='thin libpiano_a830_direct.dylib beside gpu_bvh.metallib')
parser.add_argument('build', type=Path, help='matching Direct build directory')
args = parser.parse_args()
env = dict(os.environ, PIANO_BUNDLE_ARCH=subprocess.check_output(
    ['xcrun', 'lipo', '-archs', args.dylib], text=True).strip())

wrong_count = 'unexpected adaptive submissions'
mutations = [
    ('large', '_metrics.record(grid, group, threads, indirect != nil);',
     '_metrics.record({1,1,1}, group, threads, indirect != nil);', wrong_count),
    ('handler', 'if (!handler)\n        return;\n    _observed.store(true,',
     'if (!handler)\n        return;\n    _observed.store(false,', wrong_count),
    ('poll', 'status\n{\n    _observed.store(true,', 'status\n{\n    _observed.store(false,', wrong_count),
    ('signal', 'shared.signaledValue = value;', 'shared.signaledValue = 0;',
     'event did not signal independently'),
    ('wait', 'if (wait != _waits.end() &&', 'if (false && wait != _waits.end() &&',
     ('event wait executed too early', 'worker stalled without another commit')),
    ('auto', 'combined.dispatches[start].barrier_before = true;',
     'combined.dispatches[start].barrier_before = false;', 'missing inter-command dependency'),
]
out = here.parents[1] / 'out'
out.mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(dir=out) as folder:
    root = Path(folder)
    subprocess.run([here / 'prepare.sh', root / 'src'], check=True)
    c179 = root / 'src/tooling/metal/c179'
    bundle_name = subprocess.check_output(
        ['python3', str(root / 'src/tooling/k27/plugin-name.py'), '--header',
         str(args.prepared / 'work/piano/package/PianoA830/adreno830/NativeAdrenoABI.h'), '--bundle'],
        text=True).strip()
    commands = c179 / 'direct/DirectCommands.inc'
    original = commands.read_text()
    for name, old, new, error in [('control', None, None, None), *mutations]:
        if old and original.count(old) != 1:
            raise SystemExit(f'stale mutation {name}')
        commands.write_text(original.replace(old, new) if old else original)
        dest = root / name
        dest.mkdir()
        (dest / 'work').symlink_to((args.prepared / 'work').resolve())
        release = args.prepared / 'release'
        if release.exists():
            (dest / 'release').write_bytes(release.read_bytes())
        subprocess.run(['bash', c179 / 'relink-plugin.sh', '--no-vulkan-icd', dest, args.dylib],
                       env=env, check=True, stdout=subprocess.DEVNULL)
        scenarios = [name] if old else [m[0] for m in mutations]
        result = subprocess.run(['bash', c179 / 'direct/test-bundle-host.sh',
                                 dest / bundle_name, args.build, dest / 'host',
                                 *('adaptive-' + case for case in scenarios)],
                                env=env, text=True, capture_output=True, timeout=45)
        if not old:
            if result.returncode:
                raise SystemExit(result.stdout + result.stderr)
            print('PASS controls', flush=True)
            continue
        failures = error if isinstance(error, tuple) else (error,)
        if result.returncode != 1 or not any('FAIL ' + text in result.stdout for text in failures):
            raise SystemExit(f'{name} survived or failed unexpectedly\n{result.stdout}{result.stderr}')
        print(f'PASS rejected {name}', flush=True)
print(f'PASS {len(mutations)} bundle mutations')
