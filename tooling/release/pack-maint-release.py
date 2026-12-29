#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Make the release the tablet installs itself from (docs/maintenance-release.md): the four prebuilt archives, installer.img, their
manifest and PREBUILT-SHA256SUMS in DIST. Steps, all of them unless some are named:

  products   piano-prebuilt-kernel and -kexts, from --kernel (its kernel.build-record.json beside it, or --record) and --kexts
             (out/native-kexts of a build)
  setup      piano-prebuilt-userland and -setup, from --uefi, --live and the pinned Metal bundle (--metal checks a staged copy)
             The selector (LLVM) and the device tree (dtc, UNIXNU_RESEARCH) are made from this checkout unless --selector or --adt names one
  installer  the manifest, then installer.img for exactly these archives (tooling/installer/build-environment, in Docker), from
             --inputs and in --work
  check      the gate every release passes (tooling/build/support/prebuilt.py, guard.py); without installer.img only with --no-installer

What a build has of its owner or of the vendor is left out here: the paths of the build computer, and the firmware images in the
drivers that embed them, which the installer fills in from the tablet's own Android. --uefi is the boot image with the FD, whose vendor
drivers become a list of published files (--uefi-sources, the checkouts of uefi_recipe.SOURCES), or the folder with such a
recipe. A file with anything else of Apple's, the vendor's or a person's is refused."""
import argparse
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(REPO / 'tooling/installer'), str(REPO / 'tooling/build/support'), str(REPO / 'tooling/firmware')]
import data_object  # noqa: E402
import guard  # noqa: E402
import prebuilt  # noqa: E402
import release_files  # noqa: E402
import uefi_recipe  # noqa: E402
import userland_seed  # noqa: E402

STEPS = {   # what each needs
    'products': ('kernel', 'kexts'),
    'setup': ('uefi', 'live'),
    'installer': ('inputs', 'work'),
    'check': (),
}
BUILD = b'/build'
OWN_VALUES = ('PIANO_HW_SERIAL', 'PIANO_MACOS_SERIAL', 'PIANO_ROOT_VOLUME_UUID', 'PIANO_SYSTEMOS_UUID', 'PIANO_ADT_IDENTITY')   # make-piano-adt.py's


def neutral(data):
    """DATA with a build computer's home folder as /build, at the same length: every offset of a Mach-O stays."""
    def place(match):
        return match[0] if match[1].decode() in guard.HOME_OK else BUILD.ljust(len(match[0]), b'/')
    return guard.HOME.sub(place, data)


def products(output, kernel, record, kexts):
    """OUTPUT/kernel and OUTPUT/native-kexts."""
    target = output / prebuilt.KERNEL
    target.parent.mkdir(parents=True)
    target.write_bytes(neutral(kernel.read_bytes()))
    (output / prebuilt.RECORD).write_bytes(neutral(record.read_bytes()))
    board = runpy.run_path(str(REPO / 'tooling/build/board.py'))
    for group in board['GROUPS'].values():
        for module in (name for name in group['modules'] if name in board['MODULES']):
            source, place = kexts / module, output / 'native-kexts' / module
            if not (source / 'objects.json').is_file():
                raise ValueError(f'{source} has no objects.json: the build has no {module}')
            objects = [Path(name).name for name in json.loads((source / 'objects.json').read_text())]
            if len(set(objects)) != len(objects):
                raise ValueError(f'{module}: two objects of one name')
            calibration = source / 'gen/PianoTouchCalibration.h'
            if calibration.is_file() and 'CalibrationPresent = true' in calibration.read_text():
                raise ValueError(f'{module} was built with one tablet\'s calibration (PIANO_TOUCH_CALIBRATION)')
            place.mkdir(parents=True)
            images = {}
            for row in group.get('firmware', []):
                if row['module'] == module:
                    images.setdefault(row['unit'] + '.o', []).append((dict(row, align=3), b'', 'none'))
            for name in objects:
                if name in images:
                    data_object.write(place / name, data_object.images(images[name]))
                else:
                    (place / name).write_bytes(neutral((source / name).read_bytes()))
            (place / 'objects.json').write_text(json.dumps(objects, indent=1) + '\n')


def device_tree(work):
    """The device tree of the installed system from this repository's sources, before it has a tablet's values."""
    target = work / 'kernel.adt'
    environment = {name: value for name, value in os.environ.items() if name not in OWN_VALUES}
    subprocess.run([sys.executable, '-B', REPO / 'tooling/adt/make-piano-adt.py', target, '--identity', REPO / 'configs/k273-adt.toml',
                    '--unique-chip-id', '0x1', '--data', '--trust', '--no-wifi-address', '--no-bt-address'],
                   env=environment, stdout=subprocess.DEVNULL, check=True)
    return target


def selector(work):
    subprocess.run(['make', '-s', '-C', REPO / 'firmware/selector', f'OUT={work}'], check=True)
    return work / 'selector.bin'


FETCH = REPO / 'tooling/build/fetch-enhancement-packs.py'


def pinned_bundle(staged):
    root = Path(subprocess.check_output([sys.executable, FETCH, '--pack', 'directmetal'], text=True).strip())
    bundle, = root.glob('*.bundle')
    if staged is not None:
        def files(folder):
            return {p.relative_to(folder): p.read_bytes() for p in folder.rglob('*') if p.is_file() and p.name != '.DS_Store'}
        if staged.name != bundle.name or files(staged) != files(bundle):
            raise ValueError('--metal differs from the pinned DirectMetal bundle')
    return bundle


def setup(output, args):
    """OUTPUT/setup and OUTPUT/userland."""
    with tempfile.TemporaryDirectory() as tmp:
        encoder = sources = None
        if args.uefi.is_file():
            if not args.uefi_sources:
                raise ValueError('--uefi is an image with the vendor\'s drivers: --uefi-sources makes its recipe')
            encoder = uefi_recipe.compile_encoder(tmp)
            sources = {name: args.uefi_sources / name for name in uefi_recipe.SOURCES}
        release_files.stage(output, args.selector or selector(Path(tmp)), args.uefi, args.adt or device_tree(Path(tmp)), args.live,
                            sources, encoder, args.stock_firmware)
    place = output / prebuilt.FOLDERS['userland']
    bundle = pinned_bundle(args.metal)
    shutil.copytree(bundle, place / bundle.name)
    for name in (userland_seed.PACKAGE, userland_seed.APPLY):
        shutil.copyfile(args.live / name, place / name)


HOST_INSTALL = REPO / 'tooling/release/host-install'
HOST_LAUNCHERS = (('install.sh', 0o755), ('install.cmd', 0o644))


def installer(dist, inputs, work, revision):
    """The manifest, and installer.img with the archives' digests in it."""
    (dist / prebuilt.INSTALLER_NAME).unlink(missing_ok=True)
    sums = prebuilt.seal(dist, revision)
    subprocess.run([sys.executable, REPO / 'tooling/installer/build-environment', '--inputs', inputs, '--output', work,
                    '--prebuilt-sums', sums], check=True)
    shutil.copyfile(work / prebuilt.INSTALLER_NAME, dist / prebuilt.INSTALLER_NAME)
    prebuilt.write_sums(dist)
    for name, mode in HOST_LAUNCHERS:
        target = dist / name
        shutil.copyfile(HOST_INSTALL / name, target)
        target.chmod(mode)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('steps', nargs='*', metavar='STEP', help=' '.join(STEPS))
    parser.add_argument('--dist', type=Path, required=True)
    for name in ('kernel', 'record', 'kexts', 'selector', 'uefi', 'adt', 'live', 'metal', 'uefi-sources', 'inputs', 'work'):
        parser.add_argument('--' + name, type=Path)
    parser.add_argument('--stock-firmware', type=Path, default=uefi_recipe.default_tablet(),
                        help='folder with pinned stock touch firmware to strip out of uefi.own.bin')
    parser.add_argument('--no-installer', action='store_true', help='check the archives alone, before there is an installer.img')
    parser.add_argument('--enhancement-packs', action='store_true', help='also copy the verified DirectMetal standalone pack')
    parser.add_argument('--host-bundles', action='store_true',
                        help='also pack UniXNU-piano-<version>-{windows,macos,linux}.zip bundles')
    parser.add_argument('--bundles-dir', type=Path, help='output folder for --host-bundles (default: --dist)')
    args = parser.parse_args()
    steps = args.steps or list(STEPS)
    if unknown := [step for step in steps if step not in STEPS]:
        parser.error('no step ' + ', '.join(unknown))
    if missing := [f'--{name}' for step in STEPS if step in steps for name in STEPS[step] if getattr(args, name) is None]:
        parser.error('needs ' + ', '.join(missing))
    dist = args.dist.resolve()
    if dist.is_relative_to(REPO):
        parser.error(f'{dist} is in the repository, which holds no built archives')
    dist.mkdir(parents=True, exist_ok=True)
    revision = subprocess.check_output(['git', '-C', REPO, 'rev-parse', 'HEAD'], text=True).strip()
    with tempfile.TemporaryDirectory(dir=dist.parent, prefix='.maint-release-') as tmp:
        output = Path(tmp)
        if 'products' in steps:
            products(output, args.kernel, args.record or args.kernel.with_name(Path(prebuilt.RECORD).name), args.kexts)
            prebuilt.pack(output, dist, revision, ('kernel', 'kexts'))
        if 'setup' in steps:
            setup(output, args)
            prebuilt.pack(output, dist, revision, ('userland', 'setup'))
    if 'installer' in steps:
        installer(dist, args.inputs, args.work, revision)
    elif args.no_installer:
        (dist / prebuilt.INSTALLER_NAME).unlink(missing_ok=True)
        prebuilt.seal(dist, revision)
    if 'check' in steps:
        prebuilt.verify_clean_prebuilt(dist, installer=not args.no_installer)
        print((dist / prebuilt.SUMS_NAME).read_text(), end='')
    if args.enhancement_packs:
        subprocess.run([sys.executable, '-B', FETCH, '--dist', dist], check=True)
    if args.host_bundles:
        if args.no_installer:
            parser.error('--host-bundles requires installer.img (cannot combine with --no-installer)')
        bundles_out = args.bundles_dir.resolve() if args.bundles_dir else dist
        cmd = [sys.executable, '-B', REPO / 'tooling/release/pack-host-bundles.py',
               '--dist', dist, '--output', bundles_out]
        if args.uefi_sources:
            cmd += ['--uefi-sources', args.uefi_sources]
        subprocess.run(cmd, check=True)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f'pack-maint-release.py: {error}')
