#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The UEFI recipe of a release from the FD tooling/firmware/build-fd.sh made (docs/maintenance-release.md):

  release-uefi.py FD OUTPUT [--dtb PIANO_BOOT.dtb]     OUTPUT/uefi.recipe.json and uefi.own.bin (uefi_recipe.py)

The recipe is of the image boot_a gets behind the selector: BootShim, the FD and the boot device tree as the kernel of a boot image
of version 4 without a ramdisk. The vendor's modules are named as files of the commits in unixnu.lock, from the checkouts the FD was built
from ($UNIXNU_RESEARCH). The touch firmware in the FD is the vendor's too, and a tablet takes it from its own Android: without the folder it
came from (--stock-firmware) there is no recipe. An FD with private picker sprites is refused."""
import argparse
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import tomllib

REPO = Path(__file__).resolve().parents[2]
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', REPO / 'unixnu-research'))
CHECKOUTS = {'piano-uefi': 'piano-uefi-UniXNU-piano', 'Device-Binaries': 'Mu-Silicium-piano/Binaries', 'Mu-Silicium': 'Mu-Silicium-piano'}
sys.path[:0] = [str(REPO / 'tooling/persist'), str(REPO / 'tooling/firmware'), str(REPO / 'tooling/bootmenu')]
import uefi_recipe  # noqa: E402

PAGE, HEADER = 4096, 1584      # bytes of a page and of the header, version 4
OS_VERSION = 0x1e0001a2        # Android 15.0.0, 2026-02: what the selector's image has (tooling/switch/pack-selector.py)


def boot_image(kernel):
    """KERNEL as a boot image of version 4 with nothing else in it."""
    header = struct.pack('<8s4I16xI1536sI', b'ANDROID!', len(kernel), 0, OS_VERSION, HEADER, 4, b'', 0)
    return b''.join(part + bytes(-len(part) % PAGE) for part in (header, kernel))


def sources(work):
    """{source: folder} with the files the recipe can name, as the pinned commits have them: a build may have changed the checkouts."""
    pins, folders = tomllib.loads((REPO / 'unixnu.lock').read_text())['pin'], {}
    for name, folder in uefi_recipe.SOURCES.items():
        folders[name], archive = work / 'sources' / name, work / f'{name}.tar'
        folders[name].mkdir(parents=True)
        subprocess.run(['git', '-C', RESEARCH / CHECKOUTS[name], 'archive', '-o', archive, pins[name]['commit'], folder], check=True)
        subprocess.run(['tar', '-xf', archive, '-C', folders[name]], check=True)
    return folders


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('fd', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--dtb', type=Path, default=os.environ.get('PIANO_DTB', REPO / 'out/inputs/piano-boot.dtb'))
    parser.add_argument('--stock-firmware', type=Path, default=uefi_recipe.default_tablet(),
                        help='folder with pinned stock touch firmware (defaults to PIANO_TOUCH_FW_DIR or ../xiaomipad-8pro-mainline/firmware/novatek/piano)')
    args = parser.parse_args()
    import board_fdt
    import common
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        field, _ = common.ram_images().kernel_field(args.fd, board_fdt.prepare(args.dtb, work), work, 'persistent')
        kernel = field.read_bytes()
        runpy.run_path(str(REPO / 'tooling/bootmenu/picker_assets.py'))['verify_firmware'](kernel, policy='bundled')
        args.output.mkdir(parents=True, exist_ok=True)
        recipe = uefi_recipe.write(args.output, boot_image(kernel), sources(work), uefi_recipe.compile_encoder(work), args.stock_firmware)
    print(f'{len(recipe["files"])} external files, {recipe["own"]["bytes"]} own bytes, image {recipe["image"]["sha256"]}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        sys.exit(f'release-uefi.py: {error}')
