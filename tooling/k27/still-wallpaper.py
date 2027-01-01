#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The test images' still wallpaper (docs/drivers/gpu-userspace.md, "Allocation limits and the video wallpaper, 2026-11-12"): the files
tooling/k27/still-wallpaper.sh installs at boot, written here once, the same bytes every time.

    still-wallpaper.py OUTDIR      -> OUTDIR/still.png, OUTDIR/Metadata.plist, OUTDIR/Index.plist; prints the --file arguments

- still.png: the fallback picture, one colour (#5A4A2E, a dark ochre: neither the grey of an undrawn wallpaper nor black nor the boot
  screen's blue), 3200x2136 (the panel), about 20 KB. The login window normally shows a PNG made at boot from macOS 27.3's own
  /System/Library/Wallpapers/.default/DefaultAerial.jpg; this fallback is used only when that stock picture is missing or cannot be converted.
  The login window reads /var/db/Wallpapers/<GeneratedUID>/Wallpaper.png before it falls back to the default aerial video (macOS 26's
  code; macOS 27's console of run 20261112-104004: SecurityAgent "Failed to load wallpaper image for user with UUID ...", ImageIO
  "can't open '/var/db/Wallpapers/...'", then the video's decoder).
- Metadata.plist: what wallpaperexportd writes beside that picture, the choice it was exported from (an image file choice of the stock
  Golden Gate still picture, by still-wallpaper.sh's link in the folder System Settings lists, avoiding DefaultDesktop.heic which WallpaperAgent's SonomaTransformer remaps to dynamic):
  UseAsDesktopWallpaperAndScreenSaverWallpaper is True with ImageFormatVersion 1 and IsSystemDefault False so lock/idle export agrees.
  No Apple picture or property list is stored in this repository or staged; the stock picture is read on the tablet at run time.
- Index.plist: the account's wallpaper store (~/Library/Application Support/com.apple.wallpaper/Store/Index.plist) with the same static
  choice pinned across AllSpacesAndDisplays, Idle (macOS drops this key; the seed keeps its bytes so that ours stays recognisable) and SystemDefault, for both desktop and lock/idle wake after login; written where the
  account has none, the existing choice is ours, or (once on upgrade to v1.1.0) the store still points at our v1.0.0 DefaultDesktop.heic
  seed, Provider 'default', or Aerials.
"""
import datetime
import plistlib
import struct
import sys
import zlib
from pathlib import Path
from urllib.parse import quote

WIDTH, HEIGHT = 3200, 2136
COLOR = (0x5A, 0x4A, 0x2E)
PICTURE_PATH = '/Library/Desktop Pictures/Golden Gate.jpg'
PICTURE = 'file://' + quote(PICTURE_PATH)
# A fixed time for the store's LastSet/LastUse: the staged seed keeps its identity across rebuilds.
WHEN = datetime.datetime(2026, 11, 12, 0, 0, 0)


def png(width, height, rgb):
    """A one-colour RGB PNG (8 bits a channel), compressed whole."""
    row = b'\x00' + bytes(rgb) * width
    chunk = lambda kind, data: struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(row * height, 9)) + chunk(b'IEND', b''))


def binary(value):
    return plistlib.dumps(value, fmt=plistlib.FMT_BINARY, sort_keys=True)


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    # The form macOS 27.3 writes itself. It cannot read the type imageFile here, and plays the default Aerial instead. System Settings
    # compares the configuration byte for byte with its own, whose keys are sorted too.
    choice = {'Configuration': binary({'type': 'systemDesktopPicture', 'url': {'relative': PICTURE}}), 'Files': [],
              'Provider': 'com.apple.wallpaper.choice.image'}
    linked = {'Linked': {'Content': {'Choices': [choice], 'EncodedOptionValues': '$null', 'Shuffle': '$null'},
                         'LastSet': WHEN, 'LastUse': WHEN}, 'Type': 'linked'}
    files = {
        'still.png': png(WIDTH, HEIGHT, COLOR),
        'Metadata.plist': binary({'Content': {'Choices': [choice], 'OptionValues': '$null', 'Shuffle': '$null',
                                              'UseAsDesktopWallpaperAndScreenSaverWallpaper': True},
                                  'ImageFormatVersion': 1,
                                  'IsSystemDefault': False}),
        'Index.plist': binary({
            'AllSpacesAndDisplays': linked,
            'Displays': {},
            'Idle': linked,
            'Spaces': {},
            'SystemDefault': linked}),
    }
    for name, data in files.items():
        path = out / name
        if not path.is_file() or path.read_bytes() != data:   # unchanged files keep their time: the stage stamps stay
            path.write_bytes(data)
        print(f'--file {path}:private/var/piano/wallpaper/{name}')


if __name__ == '__main__':
    main()
