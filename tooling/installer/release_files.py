# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The files of a release that only an installation needs: what boot_a gets behind Android's kernel, the device tree before it has a
tablet's values, and this repository's programs as macOS's own updater takes them. tooling/build/support/prebuilt.py packs them as the
archive "setup"; assembly.py uses them on the tablet.

  release_files.py OUTPUT --selector BIN --uefi IMG --adt ADT --live DIR   check the files and put them in OUTPUT/setup

SELECTOR: tooling/switch's selector; IMG: the UEFI as pack-selector.py takes it, a boot image without a ramdisk; ADT: the device tree of
the persistent boot; DIR: what tooling/userland/stage.py --live wrote."""
import argparse
import importlib.util
from pathlib import Path
import re
import shutil
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import device_tree  # noqa: E402
import userland_seed  # noqa: E402

NAMES = ('selector.bin', 'uefi.img', 'kernel.adt', userland_seed.PACKAGE, userland_seed.APPLY)


def problems(directory):
    """What keeps DIRECTORY from being a release's setup files; [] for one an installation can use."""
    directory, found = Path(directory), []
    if missing := [name for name in NAMES if not (directory / name).is_file()]:
        return ['missing ' + name for name in missing]
    spec = importlib.util.spec_from_file_location('boot_hook', HERE / 'boot-hook.py')
    hook = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(hook)
    try:
        if hook.read_android((directory / 'uefi.img').read_bytes())['ramdisk']:
            found.append('uefi.img carries a ramdisk')
    except ValueError as error:
        found.append(f'uefi.img: {error}')
    try:
        if device_tree.blank((directory / 'kernel.adt').read_bytes()) != (directory / 'kernel.adt').read_bytes():
            found.append('kernel.adt carries a tablet\'s own values')
    except ValueError as error:
        found.append(f'kernel.adt: {error}')
    try:
        userland_seed.read(directory / userland_seed.PACKAGE)
    except (ValueError, OSError) as error:
        found.append(str(error))
    package = userland_seed.digest((directory / userland_seed.PACKAGE).read_bytes())
    if not re.search(rb'\b' + package.encode() + rb'\b', (directory / userland_seed.APPLY).read_bytes()):
        found.append(f'{userland_seed.APPLY} is not for this {userland_seed.PACKAGE}')
    return found


def stage(output, selector, uefi, adt, live):
    """Put the files in OUTPUT/setup, the device tree without a tablet's values."""
    directory = Path(output) / 'setup'
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir(parents=True)
    for name, source in zip(NAMES, (selector, uefi, adt, Path(live) / userland_seed.PACKAGE, Path(live) / userland_seed.APPLY)):
        shutil.copyfile(source, directory / name)
    (directory / 'kernel.adt').write_bytes(device_tree.blank(Path(adt).read_bytes()))
    if found := problems(directory):
        raise ValueError('; '.join(found))
    return directory


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('output', type=Path)
    for name in ('selector', 'uefi', 'adt', 'live'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    print(stage(args.output, args.selector, args.uefi, args.adt, args.live))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f'release_files.py: {error}')
