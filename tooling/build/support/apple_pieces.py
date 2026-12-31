#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Where Apple's IPSW holds the four files an update takes from it: their raw (deflated) byte ranges, sizes and SHA-256.

install.sh and install.cmd fetch these ranges from Apple's server on the computer, so that an update needs no network on the tablet,
which inflates them and checks each file's own SHA-256. No byte of Apple's is in this repository or in a release: only the numbers,
in tooling/repro/apple-pieces.json, from where prebuilt.py seal() puts them into the release manifest.

  apple_pieces.py            check the record against tooling/repro/pins.json
  apple_pieces.py --update   make it again from Apple's server (reads about 31 MiB), after pins.json has gone to another macOS
"""
import hashlib
import json
from pathlib import Path
import runpy
import sys
import zlib

REPO = Path(__file__).resolve().parents[3]
PINS = REPO / 'tooling/repro/pins.json'
RECORD = REPO / 'tooling/repro/apple-pieces.json'
COMPONENTS = ('KernelCache', 'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache')   # of assembly.py update()
SUFFIX = '.deflate'   # transfer.py RAW


def rows(pins=PINS, record=RECORD):
    """The release manifest's remote_apple. ValueError when RECORD is not of the macOS in PINS."""
    pins = json.loads(Path(pins).read_text())
    ipsw, members = pins['ipsw'], {member['component']: member for member in pins['members']}
    again = f'; run {Path(__file__).relative_to(REPO)} --update'
    try:
        held = json.loads(Path(record).read_text())
        pieces = held['pieces']
    except (OSError, ValueError, KeyError) as error:
        raise ValueError(f'{record}: {type(error).__name__}{again}') from error
    if any(held.get(key) != ipsw[key] for key in ('build', 'url', 'server_sha256')) or set(pieces) != set(COMPONENTS):
        raise ValueError(f'{record}: not of macOS {ipsw["build"]}{again}')
    out = []
    for component in COMPONENTS:
        member, piece = members[component], pieces[component]
        if piece['file_sha256'] != member['sha256']:
            raise ValueError(f'{record}: another {component} than pins.json{again}')
        out.append(dict(url=ipsw['url'], offset=piece['offset'], bytes=piece['bytes'], sha256=piece['sha256'],
                        path=f'apple/{ipsw["build"]}/{member["file"]}{SUFFIX}', file_bytes=member['size'], file_sha256=member['sha256']))
    return out


def update(record=RECORD):
    """RECORD from Apple's server. Each piece is read once, inflated and compared with its pin before its numbers are written."""
    fetch = runpy.run_path(str(REPO / 'tooling/installer/fetch-inputs.py'))
    build = json.loads(PINS.read_text())['ipsw']['build']
    source = fetch['pins']()[build]
    members, pieces = {member['component']: member for member in source['members']}, {}
    for component in COMPONENTS:
        member = members[component]
        fetch['locate'](source, member)
        if member['method'] != 8:
            raise ValueError(f'{member["path"]}: ZIP method {member["method"]}, the tablet inflates method 8')
        start = fetch['data_start'](source['url'], member['header'], member['method'], source['bytes'])
        raw = fetch['get_range'](source['url'], start, start + member['compressed'] - 1, source['bytes'])
        if hashlib.sha256(zlib.decompress(raw, -15)).hexdigest() != member['sha256']:
            raise ValueError(f'{member["path"]}: not the pinned file')
        pieces[component] = dict(offset=start, bytes=len(raw), sha256=hashlib.sha256(raw).hexdigest(), file_sha256=member['sha256'])
    Path(record).write_text(json.dumps(dict(
        comment='Raw byte ranges of the IPSW, made by tooling/build/support/apple_pieces.py --update. Metadata only.',
        build=build, url=source['url'], server_sha256=source['server_sha256'], pieces=pieces), indent=1) + '\n')


if __name__ == '__main__':
    if sys.argv[1:] not in ([], ['--update']):
        sys.exit(__doc__)
    try:
        if sys.argv[1:]:
            update()
        for row in rows():
            print(f'{row["bytes"]:>10} {row["sha256"]} {row["path"]}')
    except (OSError, ValueError, KeyError) as problem:
        sys.exit(f'apple_pieces.py: {problem}')
