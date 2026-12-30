#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build-support/prebuilt.py unpack() and
# wifi.py place_firmware(): vendor images are never in a release archive and are merged from the user's own files. That project loads
# them from the Data volume; here the drivers embed them, so they are merged into the kext objects before the link.
"""Fill the vendor images a prebuilt release leaves out into the drivers that embed them ([[group.NAME.firmware]] in the
board's modules.toml), from INPUTS/firmware."""
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
import sys

REPO = Path(__file__).resolve().parents[3]
BOARD = runpy.run_path(str(REPO / 'tooling/build/board.py'))
SETS = runpy.run_path(str(REPO / 'tooling/firmware/fwsets.py'))
OBJECT = runpy.run_path(str(REPO / 'tooling/build/support/data_object.py'))   # the installer on the tablet has no compiler
MAX_FIRMWARE_BYTES = 32 << 20
MIN_FIRMWARE_BYTES = 64
ELF_FIRMWARE_NAMES = frozenset({'vpu35_4v.mbn', 'vpu35_4v_unsigned.mbn', 'gen80000_zap.mbn'})
_NOTED_STOCK = set()


def _matches_set(fwset, row, name, data, digest):
    known = SETS['find'](fwset, name)
    if not known:
        return False
    if (row.get('unit_signed') or known.get('informational')) and known['bytes'] == len(data):
        return True
    return SETS['matches'](known, len(data), digest)


def _valid_stock_firmware(name, data):
    if not data or not (MIN_FIRMWARE_BYTES <= len(data) <= MAX_FIRMWARE_BYTES):
        return False
    if name in ELF_FIRMWARE_NAMES or name.endswith(('.elf', '.mdt')):
        return data[:4] == b'\x7fELF'
    return True


def checked(row, inputs):
    """(path, digest) of a vendor image, by the same known sets the drivers' own builders accept (tooling/firmware/fwsets.py),
    or structurally validated stock firmware extracted from a newer minor HyperOS OTA on the tablet."""
    path = inputs / 'firmware' / row['file']
    if not path.is_file():
        raise ValueError(f'input: {path} is missing: {row["module"]} embeds it and a release does not carry it')
    data = path.read_bytes()
    digest, active = hashlib.sha256(data).hexdigest(), SETS['active_set']()
    candidates = [active]
    real_sets = [json.loads(p.read_text()) for p in sorted(SETS['SETS_DIR'].glob('*.json'))]
    if any(s.get('id') == active.get('id') for s in real_sets):
        candidates += [s for s in real_sets if s.get('id') != active.get('id')]
    if not any(_matches_set(fwset, row, path.name, data, digest) for fwset in candidates):
        if not _valid_stock_firmware(path.name, data):
            raise ValueError(f'input: {path} ({len(data)} bytes, sha256 {digest}) is not in the {active["id"]} firmware set (PIANO_FWSET)')
        note_key = (str(path), digest)
        if note_key not in _NOTED_STOCK:
            _NOTED_STOCK.add(note_key)
            print(f'firmware: accepted tablet stock {row["file"]} ({len(data)} B, sha256 {digest[:16]}...) outside {active["id"]}',
                  flush=True)
    return path, digest


def rows(groups):
    return [(group, row) for group in groups for row in BOARD['GROUPS'][group].get('firmware', [])]


def problems(inputs, groups):
    found = []
    for _, row in rows(groups):
        try:
            checked(row, inputs)
        except ValueError as error:
            found.append(str(error))
    return found


def digests(output, inputs, stamps):
    """{group: {file: digest}} of the images the link fills in: none for a driver compiled here, which embeds its own."""
    found = {}
    for group, row in rows(group for group, stamp in stamps.items() if stamp.endswith('\nprebuilt')):
        found.setdefault(group, {})[row['file']] = checked(row, inputs)[1]
    return found


def fill_in(group, module, objects, directory, inputs, copy):
    """The objects of MODULE with its images: a unit of that name is replaced; one the driver has weak defaults for is added, and the
    defaults dropped as its builder drops them."""
    units = {}
    for _, row in rows([group]):
        if row['module'] == module:
            units.setdefault(row['unit'], []).append((row, *checked(row, inputs)))
    for unit, images in units.items():
        built = directory / f'{unit}.o'
        added = built not in objects
        OBJECT['write'](built, OBJECT['images']((row, path.read_bytes(), digest) for row, path, digest in images))
        if added:
            listing = directory / 'objects.json'
            listing.write_text(json.dumps([str(path) for path in (*objects, built)]))
            subprocess.run([sys.executable, '-B', str(copy / 'tooling/k27/coalesce-weak.py'), str(listing), str(directory / 'linked')], check=True)
            objects = [directory / 'linked' / path.name for path in (*objects, built)]
    return objects
