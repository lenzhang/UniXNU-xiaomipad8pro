#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Do the built kexts fit in the kernel collection? The link the installer runs on the tablet, on this computer, before a release.

    python3 tooling/kc/check-kexts-fit.py KEXTDIR [--base KC] [--kernel MACHO]

KEXTDIR holds one directory per kext with its objects.json: out/native-kexts, or the unpacked kexts archive of a release. All kexts of
boards/piano/modules.toml have to be there, because each takes room from the others. They are linked by the installer's own steps
(link_descriptors() of tooling/build/support/collection.py) into a temporary directory. Vendor images a release leaves out are
counted with the largest size in firmware/known-sets, as zeros.

--base     Apple's collection the tablet has: $K273_KC, else $K273_INPUTS/kc/kc273-mac17j.bin, else out/inputs/k273/kc/
--kernel   the kernel of the release: $K27_KERNEL, else ../kernel/kernel.macho next to KEXTDIR
Exit status: 0 all fit; 1 a kext does not fit, or the link failed; 2 an input is missing, so nothing was checked."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(HERE))
from kc_native import LinkError, NativeKext, SEGMENTS  # noqa: E402

PLACEHOLDER = 4096   # a firmware unit smaller than this carries no image
OVERRIDES = ('KC_BUILDER', 'KC_NATIVE_PLACEMENT', 'KC_NATIVE_CONST_TO_TEXT', 'PIANO_K27_TREE', 'K27_RECIPE_DIR', 'NATIVE')
NO_ROOM = re.compile(r'\S+: no room for its .*')
ROOM = re.compile(r'^native placement \((\S+)\) (\S+): (largest gap .*)$', re.M)


class Missing(Exception):
    pass


def default_base():
    inputs = os.environ.get('K273_INPUTS') or REPO / 'out/inputs/k273'
    return Path(os.environ.get('K273_KC') or Path(inputs) / 'kc/kc273-mac17j.bin')


def listed(directory):
    """The objects of a kext, in link order, in DIRECTORY itself: a local build lists them by the path it had."""
    listing = directory / 'objects.json'
    if not listing.is_file():
        raise Missing(f'{listing} is missing: the kexts share the same room, so all of them are needed')
    objects = []
    for name in json.loads(listing.read_text()):
        parts = Path(name).parts
        if directory.name in parts:
            parts = parts[len(parts) - parts[::-1].index(directory.name):]
        objects.append(directory.joinpath(*parts) if not Path(*parts).is_absolute() else directory / Path(name).name)
        if not objects[-1].is_file():
            raise Missing(f'{objects[-1]} is missing ({listing} lists it)')
    return objects


def image_size(name):
    sizes = [row['bytes'] for path in sorted((REPO / 'firmware/known-sets').glob('*.json'))
             for row in json.loads(path.read_text()).get('files', []) if row['name'] == name]
    if not sizes:
        raise Missing(f'firmware/known-sets has no size for {name}')
    return max(sizes)


def fill_in(name, objects, directory, rows):
    """As fill_in() of tooling/build/support/firmware.py, with zeros for the images. Returns the objects and the bytes filled in."""
    writer = runpy.run_path(str(REPO / 'tooling/build/support/data_object.py'))
    units, total = {}, 0
    for row in rows:
        if row['module'] == name:
            units.setdefault(row['unit'], []).append(row)
    for unit, images in units.items():
        built = directory / f'{unit}.o'
        if built in objects and NativeKext([built]).sizes['__DATA_CONST'] >= PLACEHOLDER:
            continue
        sizes = [image_size(Path(row['file']).name) for row in images]
        total += sum(sizes)
        writer['write'](built, writer['images']((row, bytes(size), '0' * 64) for row, size in zip(images, sizes)))
        if built not in objects:
            listing = directory / 'objects.json'
            listing.write_text(json.dumps([str(path) for path in (*objects, built)]))
            subprocess.run([sys.executable, '-B', str(REPO / 'tooling/k27/coalesce-weak.py'), str(listing), str(directory / 'linked')],
                           check=True, stdout=subprocess.DEVNULL)
            objects = [directory / 'linked' / path.name for path in (*objects, built)]
    return objects, total


@contextlib.contextmanager
def output_to(path):
    """This process's output and its children's, in PATH."""
    sys.stdout.flush()
    sys.stderr.flush()
    saved = os.dup(1), os.dup(2)
    with open(path, 'wb') as stream:
        os.dup2(stream.fileno(), 1)
        os.dup2(stream.fileno(), 2)
        try:
            yield
        finally:
            sys.stdout.flush()
            sys.stderr.flush()
            for number, descriptor in enumerate(saved, 1):
                os.dup2(descriptor, number)
                os.close(descriptor)


def verdict(log, output, failed):
    """(whether the kexts fit, what to say) from the builder's log, the output of the whole link and its error."""
    if no_room := NO_ROOM.search(log) or NO_ROOM.search(output):
        return False, [f'FAIL: {no_room.group()}']
    if failed:
        return False, [*output.splitlines()[-30:], f'FAIL: the link did not finish: {str(failed)[:200]}']
    rooms = {segment: room for _, segment, room in ROOM.findall(log)}
    if set(rooms) != set(SEGMENTS):
        return False, [f'FAIL: the link did not say the room left in {", ".join(sorted(set(SEGMENTS) - set(rooms)))}']
    return True, [*(f'left in {segment}: {rooms[segment]}' for segment in SEGMENTS), f'PASS: all kexts fit; left in __DATA: {rooms["__DATA"]}']


def check(kexts, base, kernel):
    if not base.is_file():
        raise Missing(f"Apple's collection is missing: {base} (--base or K273_KC): without it the room for the kexts is not known")
    if not kernel.is_file():
        raise Missing(f'the kernel is missing: {kernel} (--kernel or K27_KERNEL)')
    collection = runpy.run_path(str(REPO / 'tooling/build/support/collection.py'))
    board = collection['board']()
    names = list(board['MODULES'])
    built = {name for group in board['GROUPS'].values() for name in group['modules']}   # the others are descriptors without code
    compiled = [name for name in names if name in built]
    rows = [row for group in board['GROUPS'].values() for row in group.get('firmware', [])]
    if absent := [name for name in compiled if not (kexts / name).is_dir()]:
        raise Missing(f'{kexts} lacks {", ".join(absent)}: the kexts share the same room, so all of them are needed')

    with tempfile.TemporaryDirectory(prefix='kexts-fit-') as temporary:
        temporary = Path(temporary).resolve()
        copy, out = temporary / 'repo', temporary / 'collection'
        (copy / 'out/native-kexts').mkdir(parents=True)
        out.mkdir()
        for entry in REPO.iterdir():
            if entry.name not in ('out', '.git'):
                (copy / entry.name).symlink_to(entry)
        used, filled = {}, 0
        for name in compiled:
            staged = copy / 'out/native-kexts' / name
            originals = listed(kexts / name)
            shutil.copytree(kexts / name, staged)
            objects, size = fill_in(name, [staged / path.relative_to(kexts / name) for path in originals], staged, rows)
            filled += size
            (staged / 'objects.json').write_text(json.dumps([str(path) for path in objects], indent=1) + '\n')
            used[name] = NativeKext(objects).sizes

        env = {key: value for key, value in os.environ.items() if key not in OVERRIDES}
        env |= {'KC_LINE': 'k273', 'K273_KC': str(base), 'KC_BASE': str(base), 'KC_COMPACT_LINKEDIT': '1', 'K27_KERNEL': str(kernel),
                'PYTHONDONTWRITEBYTECODE': '1'}
        output = temporary / 'output.log'
        failed = None
        with output_to(output):
            try:
                collection['link_descriptors'](copy, kernel, out / 'kernelcollection.bin', names, env)
            except (subprocess.CalledProcessError, OSError) as error:
                failed = error
        log = out / 'kernelcollection.log'
        text = log.read_text(errors='replace') if log.is_file() else ''
        said = output.read_text(errors='replace')

    print(f'{len(compiled)} kexts, {filled:#x} bytes of vendor images counted with the sizes of firmware/known-sets')
    print('static data: ' + ', '.join(f'{segment} {sum(sizes[segment] for sizes in used.values()):#x}' for segment in SEGMENTS))
    print('largest __DATA:')
    for name, sizes in sorted(used.items(), key=lambda item: -item[1]['__DATA'])[:10]:
        print(f'  {sizes["__DATA"]:#8x}  {name}')
    passed, lines = verdict(text, said, failed)
    print('\n'.join(lines))
    return 0 if passed else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('kexts', type=Path, metavar='KEXTDIR')
    parser.add_argument('--base', type=Path, default=default_base())
    parser.add_argument('--kernel', type=Path)
    args = parser.parse_args()
    kexts = args.kexts.resolve()
    if (kexts / 'native-kexts').is_dir():
        kexts = kexts / 'native-kexts'
    kernel = args.kernel or Path(os.environ.get('K27_KERNEL') or kexts.parent / 'kernel/kernel.macho')
    try:
        return check(kexts, args.base.resolve(), kernel.resolve())
    except (Missing, LinkError) as error:
        print(f'FAIL, nothing was checked: {error}')
        return 2


if __name__ == '__main__':
    sys.exit(main())
