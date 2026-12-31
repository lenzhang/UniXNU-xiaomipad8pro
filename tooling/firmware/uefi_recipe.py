#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The UEFI of a release without its vendor modules: this project's own bytes and a list of where the others come from.

The FD holds Qualcomm's drivers and panel tables and a program of Microsoft's, which their publishers keep in public repositories (SOURCES)
and a release of this project does not carry. `make` writes the recipe on the build computer; `restore` puts the same
image together on the tablet, byte for byte (the image's SHA-256 is in the recipe), from the files at the pinned commits. The compressed
volume is made again with EDK II's encoder (tooling/firmware/lzma), whose output depends on its input alone.

  uefi_recipe.py make UEFI.img OUTPUT --sources DIR     OUTPUT/uefi.recipe.json and uefi.own.bin; checked by a restore
  uefi_recipe.py restore OUTPUT UEFI.img --sources DIR  the image again, from the same folders

DIR holds a checkout of each source under its name: DIR/piano-uefi, DIR/Device-Binaries, DIR/Mu-Silicium."""
import argparse
import hashlib
import json
import lzma
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import tomllib
import uuid

REPO = Path(__file__).resolve().parents[2]
RECIPE, OWN, IMAGE = 'uefi.recipe.json', 'uefi.own.bin', 'uefi.img'
FORMAT = 1
# Pins of unixnu.lock, and the folder of each that a FD takes files nobody can build from: Qualcomm's drivers, and Microsoft's UFP program.
SOURCES = {'piano-uefi': 'uefi/Binaries', 'Device-Binaries': 'dodge',
           'Mu-Silicium': 'Silicon/Silicium/SiliciumPkg/Applications/UFP'}
TABLET_SOURCE, TABLET_BASE = 'tablet', 'tablet://stock'
TOUCH_FIRMWARE = ('novatek_nt36532_piano_fw_boe.bin', 'novatek_nt36532_piano_fw_csot.bin')
KNOWN_SETS = REPO / 'firmware/known-sets'
LZMA = uuid.UUID('ee4e5898-3914-4259-9d6e-dc7bd79403cf').bytes_le      # the GUIDed section EDK II's tools_def calls LZMA
BLOCK = 64
LEFT = 4096      # what a vendor module may differ by from its published file: headers, and this project's own patches of a few bytes


def default_tablet():
    """Local stock touch firmware folder when present on the build computer, else None."""
    env = os.environ.get('PIANO_TOUCH_FW_DIR')
    if env:
        return Path(env)
    candidate = REPO.parent / 'xiaomipad-8pro-mainline/firmware/novatek/piano'
    return candidate if candidate.is_dir() else None


def _known_digests():
    digests = set()
    for path in sorted(KNOWN_SETS.glob('*.json')):
        for row in json.loads(path.read_text())['files']:
            if row['name'] in TOUCH_FIRMWARE:
                digests.add((row['name'], row['bytes'], row['sha256']))
    return digests


def tablet_files(folder):
    """[(name, bytes)] of the pinned stock touch firmware in FOLDER, all of it: a file that is not known here cannot be told from this
    project's own bytes, and would go into a release with them."""
    if not folder or not Path(folder).is_dir():
        raise ValueError(f'no folder with the stock touch firmware ({folder or "none given"}): the vendor\'s bytes would go into {OWN}. '
                         f'Give the one the FD was built with: --stock-firmware DIR or PIANO_TOUCH_FW_DIR')
    known = _known_digests()
    found = []
    for name in TOUCH_FIRMWARE:
        path = Path(folder) / name
        if not path.is_file():
            raise ValueError(f'{folder} lacks {name}: the vendor\'s bytes would go into {OWN}')
        data = path.read_bytes()
        if (name, len(data), sha256(data)) not in known:
            raise ValueError(f'{name} does not match firmware/known-sets pins')
        found.append((name, data))
    return found


def own_firmware(plain, runs, firmware):
    """Those of FIRMWARE, [(name, bytes)], that RUNS do not take whole from files: the FD has another one, or a part is an own byte."""
    own, at = bytearray(len(plain)), 0
    for number, _, length in runs:
        if number is None:
            own[at:at + length] = b'\1' * length
        at += length
    places = [(name, plain.find(data), len(data)) for name, data in firmware]
    return [name for name, start, size in places if start < 0 or own.find(1, start, start + size) >= 0]


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def base(name):
    """The place of the source NAME's files at its pinned commit."""
    pin = tomllib.loads((REPO / 'unixnu.lock').read_text())['pin'][name]
    return f'{pin["git"].removesuffix(".git").replace("https://github.com/", "https://raw.githubusercontent.com/")}/{pin["commit"]}'


def volume(image):
    """(start, end, plain) of the one compressed volume in IMAGE."""
    at = image.find(LZMA)
    if at < 4 or image.find(LZMA, at + 1) >= 0:
        raise ValueError('the UEFI image has not one compressed volume')
    size, start = int.from_bytes(image[at - 4:at - 1], 'little'), at - 4
    if image[at - 1] != 2:   # a section of 16 MiB or more has its size after the type
        raise ValueError('the compressed volume is not a GUIDed section')
    data, = struct.unpack_from('<H', image, at + 16)
    packed = image[start + data:start + size]
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE)   # what follows its end is no second stream: see put_together()
    plain = decoder.decompress(packed)
    if not decoder.eof:
        raise ValueError('the compressed volume is cut short')
    return start + data, start + size, plain


def compile_encoder(directory):
    """tooling/firmware/lzma's program for this computer, in DIRECTORY."""
    program = Path(directory) / 'lzma-encode'
    subprocess.run(['cc', '-O2', '-D_7ZIP_ST', *sorted((REPO / 'tooling/firmware/lzma').glob('*.c')), '-o', program], check=True)
    return program


def encode(plain, encoder):
    with tempfile.TemporaryDirectory() as tmp:
        source, packed = Path(tmp) / 'plain', Path(tmp) / 'packed'
        source.write_bytes(plain)
        subprocess.run([encoder, source, packed], check=True)
        return packed.read_bytes()


def cover(plain, files):
    """PLAIN as [(file, offset, length)], the file None for bytes in none of FILES."""
    index = {}
    for number, data in enumerate(files):
        for at in range(0, len(data) - BLOCK + 1, BLOCK):
            block = data[at:at + BLOCK]
            if len(set(block)) > 4:   # padding is everywhere
                index.setdefault(block, (number, at))
    runs, at, done = [], 0, 0
    while at <= len(plain) - BLOCK:
        hit = index.get(plain[at:at + BLOCK])
        if hit is None:
            at += 1
            continue
        number, there = hit
        data, start, end = files[number], at, at + BLOCK
        while start > done and there and plain[start - 1] == data[there - 1]:
            start, there = start - 1, there - 1
        stop = there + end - start
        while end < len(plain) and stop < len(data) and plain[end] == data[stop]:
            end, stop = end + 1, stop + 1
        if start > done:
            runs.append((None, done, start - done))
        runs.append((number, there, end - start))
        done = at = end
    if done < len(plain):
        runs.append((None, done, len(plain) - done))
    return runs


def modules(plain):
    """(name, start, end) of the files of the firmware volume in PLAIN."""
    start = plain.find(b'_FVH') - 40
    if start < 0:
        raise ValueError('no firmware volume')
    header, = struct.unpack_from('<H', plain, start + 48)
    extended, = struct.unpack_from('<H', plain, start + 52)
    at = start + header
    if extended:
        at = start + (extended + struct.unpack_from('<I', plain, start + extended + 16)[0] + 7 & ~7)
    while at + 24 <= len(plain) and plain[at:at + 16] != b'\xff' * 16:
        size = int.from_bytes(plain[at + 20:at + 23], 'little')
        if plain[at + 19] & 1:
            size, = struct.unpack_from('<Q', plain, at + 24)
        if size < 24:
            raise ValueError('a file of the firmware volume has no size')
        name, section = str(uuid.UUID(bytes_le=plain[at:at + 16])), at + 24
        while section + 4 <= at + size:
            length = int.from_bytes(plain[section:section + 3], 'little')
            if length < 4 or length == 0xffffff:
                break
            if plain[section + 3] == 0x15:   # its name
                name = plain[section + 4:section + length].decode('utf-16-le', 'replace').rstrip('\0')
            section += length + 3 & ~3
        yield name, at, at + size
        at = start + (at - start + size + 7 & ~7)


def leftovers(plain, runs, files=(), vendor_indices=None):
    """The vendor's modules (most of whose bytes are in FILES) that keep more than LEFT bytes of their own: [(module, bytes)]."""
    taken, at = bytearray(len(plain)), 0
    for number, _, length in runs:
        if number is not None and (vendor_indices is None or number in vendor_indices):
            taken[at:at + length] = b'\1' * length
        at += length
    found = []
    for name, start, end in modules(plain):
        covered = taken.count(1, start, end)
        if covered * 4 > end - start and end - start - covered > LEFT and not name.startswith(OPEN):
            found.append((name, end - start - covered))
    return found


# Modules EDK II builds from source whose data tables (fonts, keys) a vendor's build of the same source has too.
OPEN = ('GraphicsConsoleDxe',)


def make(image, sources, tablet):
    """(recipe, own bytes) of IMAGE. SOURCES: {name: checkout}. TABLET: the folder with the pinned stock touch firmware the FD was built with."""
    names, files = [], []
    for name, folder in SOURCES.items():
        root = Path(sources[name])
        for path in sorted((root / folder).rglob('*')):
            if path.is_file():
                names.append((name, path.relative_to(root).as_posix()))
                files.append(path.read_bytes())
    firmware = tablet_files(tablet)
    for name, data in firmware:
        names.append((TABLET_SOURCE, name))
        files.append(data)
    start, end, plain = volume(image)
    runs = cover(plain, files)
    vendor_indices = {idx for idx, (src, _) in enumerate(names) if src != TABLET_SOURCE}
    if left := leftovers(plain, runs, vendor_indices=vendor_indices):
        raise ValueError('vendor modules with bytes the published files do not have: ' +
                         ', '.join(f'{name} ({size})' for name, size in left))
    if left := own_firmware(plain, runs, firmware):
        raise ValueError(f'the stock touch firmware is not in the FD as {tablet} has it, and {OWN} would hold the vendor\'s bytes: ' + ', '.join(left))
    used = sorted({number for number, *_ in runs if number is not None})
    place = {number: at for at, number in enumerate(used)}
    own = image[:start] + image[end:] + b''.join(plain[at:at + length] for number, at, length in runs if number is None)
    recipe_sources = {**{name: base(name) for name in SOURCES}, TABLET_SOURCE: TABLET_BASE}
    recipe = dict(format=FORMAT, image=dict(bytes=len(image), sha256=sha256(image)), volume=dict(start=start, end=end, bytes=len(plain)),
                  own=dict(bytes=len(own), sha256=sha256(own)), sources=recipe_sources,
                  files=[dict(source=names[n][0], path=names[n][1], bytes=len(files[n]), sha256=sha256(files[n])) for n in used],
                  runs=[[length] if number is None else [length, place[number], at] for number, at, length in runs])
    return recipe, own


def rebuild(recipe, own, files, encoder):
    """The image of RECIPE from OWN and FILES (the bytes of each of its files, in order). ENCODER: tooling/firmware/lzma's program.

    The tablet's own files (TABLET_SOURCE: the boot menu's touch firmware) change with an Android update, and one can be missing (None). Such
    a file takes the recipe's place when it has the same length and the volume still fits; else its place is empty, and the boot menu has
    its keys but no touch. Every published file and every other byte are the recipe's in each case."""
    if recipe.get('format') != FORMAT:
        raise ValueError(f'a UEFI recipe of format {recipe.get("format")}')
    if sha256(own) != recipe['own']['sha256']:
        raise ValueError(f'{OWN} is not the recipe\'s')
    files, changed = list(files), []
    for at, (row, data) in enumerate(zip(recipe['files'], files, strict=True)):
        if data is None or len(data) != row['bytes'] or sha256(data) != row['sha256']:
            if row['source'] != TABLET_SOURCE:
                raise ValueError(f'{row["path"]} is not the recipe\'s')
            changed.append(at)
    if changed:
        for at in changed:
            if files[at] is None or len(files[at]) != recipe['files'][at]['bytes']:
                files[at] = bytes(recipe['files'][at]['bytes'])
        image = put_together(recipe, own, files, encoder)
        if image is None:
            for at in changed:
                files[at] = bytes(recipe['files'][at]['bytes'])
            image = put_together(recipe, own, files, encoder)
        if image is None:
            raise ValueError('the UEFI made from the recipe has no room for its volume')
        for at in changed:
            taken = "the tablet's own is used" if any(files[at]) else 'the boot menu has no touch on that panel'
            print(f'CHECK note boot-menu-touch file={recipe["files"][at]["path"]}: {taken}', flush=True)
        return image
    image = put_together(recipe, own, files, encoder)
    if image is None or sha256(image) != recipe['image']['sha256']:
        raise ValueError('the UEFI made from the recipe is not the release\'s')
    return image


def put_together(recipe, own, files, encoder):
    """The image RECIPE makes of OWN and FILES, None when its volume is too long. A shorter one leaves zeros behind it, which a decoder that
    knows the volume's length does not read: no header around it changes."""
    start, end, size = (recipe['volume'][key] for key in ('start', 'end', 'bytes'))
    tail = recipe['image']['bytes'] - end
    plain, at = bytearray(), start + tail
    for length, *place in recipe['runs']:
        if place:
            plain += files[place[0]][place[1]:place[1] + length]
        else:
            plain += own[at:at + length]
            at += length
    if len(plain) != size or at != len(own):
        raise ValueError('the UEFI recipe does not add up')
    packed = encode(bytes(plain), encoder)
    if len(packed) > end - start:
        return None
    image = own[:start] + packed.ljust(end - start, b'\0') + own[start:start + tail]
    if volume(image) != (start, end, bytes(plain)):
        raise ValueError('the UEFI made from the recipe does not read back')
    return image


def problems(directory):
    """What keeps the recipe in DIRECTORY from being a release's; [] for a good one."""
    recipe, own = json.loads((Path(directory) / RECIPE).read_text()), (Path(directory) / OWN).read_bytes()
    found = [] if sha256(own) == recipe['own']['sha256'] else [f'{OWN} is not the one {RECIPE} names']
    if recipe['sources'] != {**{name: base(name) for name in SOURCES}, TABLET_SOURCE: TABLET_BASE}:
        found.append(f'{RECIPE} names other sources than unixnu.lock')
    named = {row['path'] for row in recipe['files'] if row['source'] == TABLET_SOURCE}
    if missing := [name for name in TOUCH_FIRMWARE if name not in named]:
        found.append(f'{RECIPE} does not name the vendor\'s touch firmware, so {OWN} can hold it: ' + ', '.join(missing))
    try:
        volume(own)
        found.append(f'{OWN} holds the compressed volume')
    except (ValueError, lzma.LZMAError):
        pass
    return found


def local(recipe, sources, tablet):
    """The files of RECIPE in the checkouts SOURCES and the stock touch firmware folder TABLET."""
    out = []
    for row in recipe['files']:
        if row['source'] == TABLET_SOURCE:
            if not tablet:
                raise ValueError(f'{row["path"]} requires --tablet (stock touch firmware directory)')
            out.append((Path(tablet) / row['path']).read_bytes())
        else:
            out.append((Path(sources[row['source']]) / row['path']).read_bytes())
    return out


def write(directory, image, sources, encoder, tablet):
    """The recipe of IMAGE in DIRECTORY, once a restore from it gave the same image."""
    recipe, own = make(image, sources, tablet)
    rebuild(recipe, own, local(recipe, sources, tablet), encoder)
    (directory / RECIPE).write_text(json.dumps(recipe, separators=(',', ':')) + '\n')
    (directory / OWN).write_bytes(own)
    return recipe


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('step', choices=('make', 'restore'))
    parser.add_argument('input', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--sources', type=Path, required=True)
    parser.add_argument('--tablet', type=Path, default=default_tablet(), help='folder with pinned stock touch firmware (novatek_nt36532_piano_fw_*.bin)')
    args = parser.parse_args()
    sources = {name: args.sources / name for name in SOURCES}
    with tempfile.TemporaryDirectory() as tmp:
        encoder = compile_encoder(tmp)
        if args.step == 'make':
            args.output.mkdir(parents=True, exist_ok=True)
            recipe = write(args.output, args.input.read_bytes(), sources, encoder, args.tablet)
            print(f'{len(recipe["files"])} external files, {recipe["own"]["bytes"]} own bytes, image {recipe["image"]["sha256"]}')
        else:
            recipe = json.loads((args.input / RECIPE).read_text())
            args.output.write_bytes(rebuild(recipe, (args.input / OWN).read_bytes(), local(recipe, sources, args.tablet), encoder))
            print(args.output)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        sys.exit(f'uefi_recipe.py: {error}')
