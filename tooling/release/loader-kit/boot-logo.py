#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The unit's boot logo for a loader kit: render it on the tablet, check it, hand it to compose.

  boot-logo.py fetch --ssh 'ssh -o BatchMode=yes UNIT' --out FILE [--force] [--timeout 60]
  boot-logo.py check FILE

The Apple glyph is generated ON THE TABLET from the installed macOS (tooling/persist/generate-boot-logo.js, run by the
tablet's own /usr/bin/osascript, the same transport pad_install.py's stage_boot_logo uses) and never exists in the repo. `fetch`
runs it over ssh to the unit's macOS, checks the checksummed reply and the PBLG file, and writes FILE (mode 0600). The file is
what compose takes as `--boot-logo PAD=FILE` and writes to EFI/UniXNU/boot-logo.bin of the forward ESP. `check` validates a
file and prints its record (sha256, bytes, width, height); it prints no pixels.
"""
import argparse
import base64
import hashlib
import json
import os
import re
import shlex
import struct
import subprocess
import sys
import zlib
from pathlib import Path

GENERATOR = Path(__file__).resolve().parents[2] / 'persist/generate-boot-logo.js'
LIMIT = 32 + 1024 * 1024
# pad_install.py stage_boot_logo's remote shell, as it is: the JXA generator comes in on stdin, the checksummed base64 goes out.
REMOTE_SHELL = r"""set -eu
umask 077
dir=$(/usr/bin/mktemp -d /private/tmp/piano-boot-logo.XXXXXX)
trap '/bin/rm -f "$dir/boot-logo.bin"; /bin/rmdir "$dir"' EXIT
logo="$dir/boot-logo.bin"
/usr/bin/osascript -l JavaScript - "$logo" >&2
sum=$(/usr/bin/shasum -a 256 "$logo")
printf 'BOOT_LOGO %s\n' "${sum%% *}"
/usr/bin/base64 -i "$logo"
printf '\nBOOT_LOGO_END\n'
"""


def validate(data):
    """The record of DATA when it is a PBLG v1 A8 bitmap (<= 1024x1024, CRC of the bitmap), else ValueError."""
    if not 32 <= len(data) <= LIMIT:
        raise ValueError(f'{len(data)} bytes is not a boot logo file (a 32-byte header and at most 1024x1024)')
    magic, version, width, height, fmt, stride, length, crc = struct.unpack_from('<4s7I', data)
    if (magic != b'PBLG' or version != 1 or fmt != 1 or not 0 < width <= 1024 or not 0 < height <= 1024
            or stride != width or length != width * height or length != len(data) - 32 or crc != zlib.crc32(data[32:])):
        raise ValueError('not a PBLG version 1 A8 bitmap, the output of generate-boot-logo.js')
    return {'sha256': hashlib.sha256(data).hexdigest(), 'bytes': len(data), 'width': width, 'height': height}


def reply(stdout):
    """The logo bytes of the tablet's reply (BOOT_LOGO <sha256> / base64 / BOOT_LOGO_END), checksum and file checked."""
    match = re.search(r'^BOOT_LOGO ([0-9a-f]{64})\n([A-Za-z0-9+/=\n]+)\nBOOT_LOGO_END$', stdout, re.M)
    if not match:
        raise ValueError('no boot logo in the tablet\'s reply')
    encoded = match[2].replace('\n', '')
    if len(encoded) > 4 * ((LIMIT + 2) // 3):
        raise ValueError('the boot logo reply exceeds the file limit')
    data = base64.b64decode(encoded, validate=True)
    if hashlib.sha256(data).hexdigest() != match[1]:
        raise ValueError('the boot logo reply\'s SHA-256 does not match its bytes')
    validate(data)
    return data


def fetch(ssh, out, force, timeout):
    if out.exists() and not force:
        raise SystemExit(f'{out} exists (--force replaces it)')
    with GENERATOR.open('rb') as source:
        result = subprocess.run([*shlex.split(ssh), REMOTE_SHELL], stdin=source, capture_output=True, text=True, timeout=timeout)
    if result.returncode != 0:
        raise SystemExit(f'the tablet could not render the logo (rc {result.returncode}): {result.stderr.strip()[:300]}')
    try:
        data = reply(result.stdout)
    except ValueError as error:
        raise SystemExit(f'boot logo rejected: {error}') from None
    temp = out.with_name(out.name + '.part')
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, 'wb') as stream:
        stream.write(data)
    os.replace(temp, out)
    return validate(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='action', required=True)
    get = sub.add_parser('fetch')
    get.add_argument('--ssh', required=True, help='the command that reaches the unit\'s macOS, e.g. "ssh -o BatchMode=yes pad1"')
    get.add_argument('--out', type=Path, required=True)
    get.add_argument('--force', action='store_true')
    get.add_argument('--timeout', type=int, default=60)
    look = sub.add_parser('check')
    look.add_argument('file', type=Path)
    args = parser.parse_args()
    if args.action == 'fetch':
        record = fetch(args.ssh, args.out, args.force, args.timeout)
    else:
        try:
            record = validate(args.file.read_bytes())
        except (OSError, ValueError) as error:
            raise SystemExit(f'{args.file}: {error}') from None
    print(json.dumps(record, sort_keys=True))


if __name__ == '__main__':
    main()
