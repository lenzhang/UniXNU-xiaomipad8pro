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
PURE_BUNDLE = '/private/var/piano/direct-pure/NativeAdrenoMetal.bundle'
RECEIPT = '/private/var/db/piano-userland/receipt.tsv'


def stage_bundle(source, target, bundle, *, side_by_side=False):
    rows = []
    for line in (source / 'manifest.tsv').read_text().splitlines():
        if not line or line.startswith('#'):
            continue
        fields = line.split('\t')
        if fields[8].startswith(BUNDLE + '/'):
            fields[8] = bundle + fields[8][len(BUNDLE):]
        elif not (side_by_side and fields[8].startswith(PURE_BUNDLE + '/')):
            continue
        path = target / fields[7]
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source / fields[7], path)
        rows.append('\t'.join(fields))
    assert rows, f'no NativeAdrenoMetal files in {source}'
    (target / 'manifest.tsv').write_text('\n'.join(rows) + '\n')


def bundle_members(source):
    """The paths inside the installed bundle (relative to BUNDLE) that the stage SOURCE's manifest installs."""
    members = set()
    for line in (source / 'manifest.tsv').read_text().splitlines():
        if line and not line.startswith('#'):
            dest = line.split('\t')[8]
            if dest.startswith(BUNDLE + '/'):
                members.add(dest[len(BUNDLE) + 1:])
    return members


def bundle_bytes(source, bundle=BUNDLE):
    """{member: sha256} of the bundle rows the stage SOURCE's manifest installs (field 7: the row's sha256)."""
    rows = {}
    for line in (source / 'manifest.tsv').read_text().splitlines():
        if line and not line.startswith('#'):
            fields = line.split('\t')
            if fields[8].startswith(BUNDLE + '/'):
                rows[fields[8][len(BUNDLE) + 1:]] = fields[6]
    return rows


def apply(rig, source, installer, bundle, *, mode='--live', refused=None, side_by_side=False):
    stage = rig.tmp / 'stage'
    shutil.rmtree(stage)
    stage.mkdir()
    stage_bundle(source, stage, bundle, side_by_side=side_by_side)
    code, output = rig.run(mode, installer)
    if refused:
        assert code != 0 and refused in output, output
    else:
        assert code == 0 and f'{mode} done: ok' in output, output
        subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', rig.root(bundle)], check=True)
    return output


def assert_quarantined(rig, bundle, member, data, output):
    installed = rig.root(bundle)
    assert not (installed / member).exists()
    saved, = (installed.parent / '.piano-bundle-quarantine').glob(f'*/{member}')
    assert saved.read_bytes() == data
    assert f'{bundle}/{member}: quarantined unmanifested bundle entry' in output


def exercise_coinstalled(root, old, new, rollback):
    rig = ts.Rig(root, '/bin/sh')
    install = HERE / 'install.sh'
    apply(rig, old, install, BUNDLE, mode='--boot')
    apply(rig, new, install, BUNDLE, side_by_side=True)
    subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', rig.root(PURE_BUNDLE)], check=True)
    assert rig.root(BUNDLE + '/Contents/MacOS/libvulkan_freedreno.dylib').is_file()
    assert not rig.root(PURE_BUNDLE + '/Contents/MacOS/libvulkan_freedreno.dylib').exists()
    print('PASS sealed pure Direct and the default hybrid coexist in their installed paths')

    changed = rig.root(PURE_BUNDLE + '/Contents/MacOS/NativeAdrenoMetal')
    original = changed.read_bytes()
    changed.write_bytes(original + b'fixture change')
    receipt = rig.root(RECEIPT).read_bytes()
    apply(rig, old, rollback, BUNDLE, mode='--check-retirements',
          refused='changed signed-bundle retirement refused; prior receipt kept')
    assert rig.root(RECEIPT).read_bytes() == receipt
    changed.write_bytes(original)
    print('PASS changed pure Direct executable blocks rollback before the receipt changes')

    member = 'Contents/MacOS/untracked'
    loose = b'extra unsigned file'
    rig.root(f'{PURE_BUNDLE}/{member}').write_bytes(loose)
    output = apply(rig, new, install, BUNDLE, side_by_side=True)
    assert_quarantined(rig, PURE_BUNDLE, member, loose, output)
    subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', rig.root(PURE_BUNDLE)], check=True)
    assert rig.root(RECEIPT).read_bytes() == receipt
    print('PASS install quarantines an untracked file and verifies the pure Direct seal')

    apply(rig, old, rollback, BUNDLE)
    assert not any(path.is_file() for path in rig.root(PURE_BUNDLE).rglob('*'))
    print('PASS rollback retired pure Direct and restored the signed predecessor bundle')


def exercise(root, old, new, rollback, bundle):
    install = HERE / 'install.sh'
    # The members only one side's bundle has: the forward install retires the old-only ones and installs the new-only
    # ones, the rollback the converse (Step 3.6.37's Pure bundle drops the ICD and nam-gl-compiler; earlier transitions
    # added the Direct dylib and retired nam-gl-compiler). A transition with the same members (Step 3.6.38: rebuilt bytes only)
    # retires and adds nothing: the clean forward and rollback still run with deep strict verification.
    old_members, new_members = bundle_members(old), bundle_members(new)
    old_only = [bundle + '/' + name for name in sorted(old_members - new_members)]
    new_only = [bundle + '/' + name for name in sorted(new_members - old_members)]
    assert old_only or new_only or bundle_bytes(old, bundle) != bundle_bytes(new, bundle), 'the transition changes nothing in the bundle'
    rig = ts.Rig(root / 'clean', '/bin/sh')
    apply(rig, old, install, bundle, mode='--boot')
    apply(rig, new, install, bundle)
    assert all(rig.root(path).is_file() for path in new_only) and not any(rig.root(path).exists() for path in old_only)
    print(f'PASS clean forward with deep strict verification (retired {len(old_only)}, added {len(new_only)})')
    apply(rig, old, rollback, bundle)
    assert all(rig.root(path).is_file() for path in old_only) and not any(rig.root(path).exists() for path in new_only)
    print('PASS clean rollback with deep strict verification')

    retirees = (old_only[0] if old_only else None, new_only[0] if new_only else None)
    for name, initial, target, retiree, installer in (
        *((('forward', old, new, retirees[0], install),) if retirees[0] else ()),
        *((('rollback', new, old, retirees[1], rollback),) if retirees[1] else ()),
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
    member = 'Contents/MacOS/NativeAdrenoMetal.pre-c176.bak'
    loose = b'manual backup of the prior executable'
    rig.root(f'{bundle}/{member}').write_bytes(loose)
    output = apply(rig, new, install, bundle)
    assert_quarantined(rig, bundle, member, loose, output)
    print('PASS live update quarantines the manual backup and verifies the new seal')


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
    parser.add_argument('--side-by-side', action='store_true', help='exercise the separately installed pure Direct bundle')
    args = parser.parse_args()
    temp_parent = Path(os.environ['TMPDIR']) if 'TMPDIR' in os.environ else None
    with tempfile.TemporaryDirectory(dir=temp_parent, prefix='piano-bundle-transition.') as tmp:
        root = Path(tmp)
        rollback = root / 'rollback-kit'
        pins = {}
        compose['archive_rollback'](args.previous_live, rollback, pins, '/private/var/piano/userland')
        for name, expected in pins['userland_rollback'].items():
            assert compose['digest'](rollback / name) == expected
        subprocess.run(['/bin/sh', '-n', rollback / 'apply-update.sh'], check=True)
        for name, bundle in (('installed', BUNDLE), ('system', SYSTEM_BUNDLE)):
            print(f'NativeAdrenoMetal at {bundle}')
            exercise(root / name, args.previous_live / 'staging', args.new_stage,
                     rollback / 'install-rollback.sh', bundle)
            if args.pure_stage:
                exercise_pure(root / (name + '-pure'), args.new_stage, args.pure_stage, bundle)
        if args.side_by_side:
            exercise_coinstalled(root / 'side-by-side', args.previous_live / 'staging', args.new_stage,
                                 rollback / 'install-rollback.sh')


if __name__ == '__main__':
    main()
