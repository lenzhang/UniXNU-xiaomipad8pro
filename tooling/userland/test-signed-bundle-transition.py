#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Rehearse forward and rollback of the release-signed NativeAdrenoMetal on a scratch root."""
import argparse
import importlib.util
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('test_stage', HERE / 'test-stage.py')
ts = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ts)
compose = runpy.run_path(str(HERE.parent / 'release/compose-step36p16.py'))
BUNDLE = '/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle'
SYSTEM_BUNDLE = '/Library/Application Support/MetalDrivers/NativeAdrenoMetal.bundle'
RECEIPT = '/private/var/db/piano-userland/receipt.tsv'


def stage_bundle(source, target, bundle):
    rows = []
    for line in (source / 'manifest.tsv').read_text().splitlines():
        if not line or line.startswith('#'):
            continue
        fields = line.split('\t')
        if not fields[8].startswith(BUNDLE + '/'):
            continue
        fields[8] = bundle + fields[8][len(BUNDLE):]
        path = target / fields[7]
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source / fields[7], path)
        rows.append('\t'.join(fields))
    assert rows, f'no NativeAdrenoMetal files in {source}'
    (target / 'manifest.tsv').write_text('\n'.join(rows) + '\n')


def apply(rig, source, installer, bundle, *, mode='--live', refused=None):
    stage = rig.tmp / 'stage'
    shutil.rmtree(stage)
    stage.mkdir()
    stage_bundle(source, stage, bundle)
    code, output = rig.run(mode, installer)
    if refused:
        assert code != 0 and refused in output, output
    else:
        assert code == 0 and f'{mode} done: ok' in output, output
        subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', rig.root(bundle)], check=True)
    return code


def exercise(root, old, new, rollback, bundle):
    install = HERE / 'install.sh'
    old_helper = bundle + '/Contents/MacOS/nam-gl-compiler'
    direct_dylib = bundle + '/Contents/MacOS/libpiano_a830_direct.dylib'
    rig = ts.Rig(root / 'clean', '/bin/sh')
    apply(rig, old, install, bundle, mode='--boot')
    apply(rig, new, install, bundle)
    assert rig.root(direct_dylib).is_file() and not rig.root(old_helper).exists()
    print('PASS clean forward with deep strict verification')
    apply(rig, old, rollback, bundle)
    assert rig.root(old_helper).is_file() and not rig.root(direct_dylib).exists()
    print('PASS clean rollback with deep strict verification')

    for name, initial, target, retiree, installer in (
        ('forward', old, new, old_helper, install),
        ('rollback', new, old, direct_dylib, rollback),
    ):
        rig = ts.Rig(root / name, '/bin/sh')
        apply(rig, initial, install, bundle, mode='--boot')
        receipt = rig.root(RECEIPT).read_bytes()
        with rig.root(retiree).open('ab') as modified:
            modified.write(b'fixture change')
        before = rig.root(retiree).read_bytes()
        refusal = 'changed signed-bundle retirement refused; prior receipt kept'
        if name == 'rollback':
            apply(rig, target, installer, bundle, mode='--check-retirements', refused=refusal)
        apply(rig, target, installer, bundle, refused=refusal)
        assert rig.root(retiree).read_bytes() == before
        assert rig.root(RECEIPT).read_bytes() == receipt
        print(f'PASS modified {Path(retiree).name} refused on {name} with an identical prior receipt')

    rig = ts.Rig(root / 'seal', '/bin/sh')
    apply(rig, old, install, bundle, mode='--boot')
    receipt = rig.root(RECEIPT).read_bytes()
    rig.root(bundle + '/Contents/MacOS/untracked').write_bytes(b'extra unsigned file')
    apply(rig, new, install, bundle, refused='bundle seal verification failed; prior receipt kept')
    assert rig.root(RECEIPT).read_bytes() == receipt
    print('PASS deep strict refusal for an untracked bundle member')


def exercise_pure(root, hybrid, pure, bundle):
    install = HERE / 'install.sh'
    rig = ts.Rig(root, '/bin/sh')
    icd = rig.root(bundle + '/Contents/MacOS/libvulkan_freedreno.dylib')
    icd.parent.mkdir(parents=True)
    icd.write_bytes(b'earlier ICD on the base system')
    apply(rig, hybrid, install, bundle, mode='--boot')
    apply(rig, pure, install, bundle)
    assert not icd.exists()
    apply(rig, hybrid, install, bundle)
    assert icd.is_file()
    print('PASS hybrid to pure retires the ICD despite a saved original, and rollback restores the hybrid seal')

    receipt = rig.root(RECEIPT).read_bytes()
    with icd.open('ab') as modified:
        modified.write(b'fixture change')
    changed = icd.read_bytes()
    refusal = 'changed signed-bundle retirement refused; prior receipt kept'
    apply(rig, pure, install, bundle, mode='--check-retirements', refused=refusal)
    apply(rig, pure, install, bundle, refused=refusal)
    assert icd.read_bytes() == changed and rig.root(RECEIPT).read_bytes() == receipt
    print('PASS altered ICD refuses retirement before changing the prior receipt')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('previous_live', type=Path, help='sealed prior live directory including staging and archive')
    parser.add_argument('new_stage', type=Path)
    parser.add_argument('--pure-stage', type=Path, help='optional signed Phase 3c stage to test against the hybrid stage')
    args = parser.parse_args()
    temp_parent = Path(os.environ['TMPDIR']) if 'TMPDIR' in os.environ else None
    with tempfile.TemporaryDirectory(dir=temp_parent, prefix='piano-bundle-transition.') as tmp:
        root = Path(tmp)
        rollback = root / 'rollback-kit'
        pins = {}
        compose['archive_rollback'](args.previous_live, rollback, pins)
        for name, expected in pins['userland_rollback'].items():
            assert compose['digest'](rollback / name) == expected
        subprocess.run(['/bin/sh', '-n', rollback / 'apply-update.sh'], check=True)
        for name, bundle in (('installed', BUNDLE), ('system', SYSTEM_BUNDLE)):
            print(f'NativeAdrenoMetal at {bundle}')
            exercise(root / name, args.previous_live / 'staging', args.new_stage,
                     rollback / 'install-rollback.sh', bundle)
            if args.pure_stage:
                exercise_pure(root / (name + '-pure'), args.new_stage, args.pure_stage, bundle)


if __name__ == '__main__':
    main()
