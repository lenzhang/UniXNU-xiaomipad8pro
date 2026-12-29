# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The files of a release that only an installation needs: what boot_a gets behind Android's kernel, the device tree before it has a
tablet's values, and this repository's programs as macOS's own updater takes them. tooling/build/support/prebuilt.py packs them as the
archive "setup"; assembly.py uses them on the tablet.

  release_files.py OUTPUT --selector BIN --uefi IMG --adt ADT --live DIR [--uefi-sources DIR]
                                                       check the files and put them in OUTPUT/setup

SELECTOR: tooling/switch's selector; IMG: the UEFI as pack-selector.py takes it, a boot image without a ramdisk; ADT: the device tree of
the persistent boot; DIR: what tooling/userland/stage.py --live wrote.

The UEFI image has the vendor's drivers in it, so a release has its recipe instead (tooling/firmware/uefi_recipe.py), made with
--uefi-sources, the checkouts of its publishers' repositories; IMG can also be the folder of a recipe made before. The tablet makes the
image from it (uefi() below). With an image alone, that is staged, for a build that stays with its owner."""
import argparse
import importlib.util
import json
from pathlib import Path
import re
import shutil
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / 'firmware')]
import device_tree  # noqa: E402
import uefi_recipe  # noqa: E402
import userland_seed  # noqa: E402

UEFI = uefi_recipe.IMAGE
RECIPE = (uefi_recipe.RECIPE, uefi_recipe.OWN)   # in its place in a release
NAMES = ('selector.bin', 'kernel.adt', userland_seed.PACKAGE, userland_seed.APPLY)


def _image_problems(image):
    spec = importlib.util.spec_from_file_location('boot_hook', HERE / 'boot-hook.py')
    hook = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(hook)
    try:
        return [f'{UEFI} carries a ramdisk'] if hook.read_android(image)['ramdisk'] else []
    except ValueError as error:
        return [f'{UEFI}: {error}']


def recipe_rows(recipe):
    """[(url, sha256, bytes)] of the published files RECIPE asks for, in order."""
    return [(f'{recipe["sources"][row["source"]]}/{row["path"]}', row['sha256'], row['bytes']) for row in recipe['files']]


def uefi_rows(directory):
    """[(url, sha256, bytes)] of the published files DIRECTORY's UEFI recipe asks for, or [] when UEFI is already built."""
    directory = Path(directory)
    if (directory / UEFI).is_file() or not (directory / RECIPE[0]).is_file():
        return []
    return recipe_rows(json.loads((directory / RECIPE[0]).read_text()))


def uefi(directory, encoder, fetch):
    """The UEFI image in DIRECTORY, made from a release's recipe where there is one. FETCH([(url, sha256, bytes)]) gives the published
    files as bytes, in that order."""
    directory = Path(directory)
    if not (directory / UEFI).is_file():
        recipe = json.loads((directory / RECIPE[0]).read_text())
        files = fetch(recipe_rows(recipe))
        image = uefi_recipe.rebuild(recipe, (directory / RECIPE[1]).read_bytes(), files, encoder)
        if found := _image_problems(image):
            raise ValueError('; '.join(found))
        (directory / UEFI).write_bytes(image)
    return directory / UEFI


def problems(directory):
    """What keeps DIRECTORY from being a release's setup files; [] for one an installation can use."""
    directory, found = Path(directory), []
    if missing := [name for name in (*NAMES, *(() if (directory / UEFI).is_file() else RECIPE)) if not (directory / name).is_file()]:
        return ['missing ' + name for name in missing]
    if (directory / UEFI).is_file():
        found += _image_problems((directory / UEFI).read_bytes())
    else:
        found += uefi_recipe.problems(directory)
    try:
        if device_tree.blank((directory / 'kernel.adt').read_bytes()) != (directory / 'kernel.adt').read_bytes():
            found.append('kernel.adt carries a tablet\'s own values')
        found += [f'kernel.adt: {problem}' for problem in device_tree.slot_problems((directory / 'kernel.adt').read_bytes())]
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


def stage(output, selector, image, adt, live, sources=None, encoder=None, tablet=None):
    """Put the files in OUTPUT/setup, the device tree without a tablet's values. IMAGE: the UEFI or the folder with its recipe. SOURCES: {name: checkout} (uefi_recipe.SOURCES)."""
    directory = Path(output) / 'setup'
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir(parents=True)
    if Path(image).is_dir():
        for name in RECIPE:
            shutil.copyfile(Path(image) / name, directory / name)
    elif found := _image_problems(Path(image).read_bytes()):
        raise ValueError('; '.join(found))
    elif sources:
        uefi_recipe.write(directory, Path(image).read_bytes(), sources, encoder, tablet)
    else:
        shutil.copyfile(image, directory / UEFI)
    for name, source in zip(NAMES, (selector, adt, Path(live) / userland_seed.PACKAGE, Path(live) / userland_seed.APPLY)):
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
    parser.add_argument('--uefi-sources', type=Path)
    parser.add_argument('--stock-firmware', type=Path, default=uefi_recipe.default_tablet())
    args = parser.parse_args()
    sources = args.uefi_sources and {name: args.uefi_sources / name for name in uefi_recipe.SOURCES}
    with tempfile.TemporaryDirectory() as tmp:
        encoder = uefi_recipe.compile_encoder(tmp) if sources else None
        print(stage(args.output, args.selector, args.uefi, args.adt, args.live, sources, encoder, args.stock_firmware))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f'release_files.py: {error}')
