#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Give the large members of a pins document the digests of their pieces, so that a download which goes wrong in one place is repaired
there (tooling/installer/fetch-inputs.py, whose CHUNK is the size of a piece) and not fetched again whole.

  pin-pieces.py PINS.json IPSW      PINS.json: tooling/repro/pins-BUILD.json; IPSW: that build's, on this computer

A piece is CHUNK of the bytes the IPSW stores for the member; members of one piece get none. The first 128 bits of each SHA-256 are
kept: they find an accident, and the member's own SHA-256 still decides. Nothing is written unless each member's content has its
pinned SHA-256.
"""
import hashlib
import json
from pathlib import Path
import runpy
import struct
import sys
import zipfile
import zlib

CHUNK = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'installer/fetch-inputs.py'))['CHUNK']


def pieces(ipsw, entry, sha256):
    """The digests of the pieces of ENTRY in the open file IPSW. ValueError when its content does not have SHA256."""
    ipsw.seek(entry.header_offset + 26)
    ipsw.seek(sum(struct.unpack('<HH', ipsw.read(4))), 1)
    inflate = zlib.decompressobj(-15).decompress if entry.compress_type == zipfile.ZIP_DEFLATED else bytes
    whole, found, left = hashlib.sha256(), [], entry.compress_size
    while left:
        piece = ipsw.read(min(CHUNK, left))
        if not piece:
            raise ValueError(f'{entry.filename}: the IPSW ends early')
        found.append(hashlib.sha256(piece).hexdigest()[:32])
        whole.update(inflate(piece))
        left -= len(piece)
    if whole.hexdigest() != sha256:
        raise ValueError(f'{entry.filename}: SHA-256 {whole.hexdigest()}, pinned {sha256}')
    return found


def main(pins_path, ipsw_path):
    pins = json.loads(Path(pins_path).read_text())
    with zipfile.ZipFile(ipsw_path) as archive, open(ipsw_path, 'rb') as ipsw:
        for member in pins['members']:
            entry = archive.getinfo(member['path'])
            member.pop('pieces', None)
            if entry.compress_size > CHUNK:
                found = pieces(ipsw, entry, member['sha256'])
                member['pieces'] = dict(bytes=CHUNK, sha256_128=' '.join(found))
                print(f'{member["file"]}: {len(found)} pieces', flush=True)
    Path(pins_path).write_text(json.dumps(pins, indent=1) + '\n')


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    try:
        main(*sys.argv[1:])
    except (OSError, ValueError, KeyError, zipfile.BadZipFile) as error:
        sys.exit(f'pin-pieces.py: {error}')
