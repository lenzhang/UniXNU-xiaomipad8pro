#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Write ONE unit's Mac identity file (docs/identity.md section 10).

    tooling/identity/gen-unit-identity.py [--installed] OUT.toml

OUT.toml is normally ~/.config/piano/<hw-serial>/mac-identity.toml, the unit being the 8-hex ABL serial a build passes as
PIANO_HW_SERIAL: tooling/k27/build-native-image.sh hands the file to make-piano-adt.py --unit-identity when it exists, and
builds the ADT it always built without it. The values (unit_identity.py has the formats) are a new identity for this
unit from the system's cryptographic random source, never another device's.

The file is created with mode 0600 and never overwritten: a unit keeps the identity it signed in with (an existing file is
refused). The only output is "wrote OUT": the values are never printed. Keep a copy with the unit's records; without the
file the next image has no unit identity.

--installed: the unit runs macOS already and never had a file. Its keychain items are wrapped under the build's chip identity, so
the file leaves that out and the unit keeps the one it has."""
import argparse
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from unit_identity import generate, render  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('output', type=Path, help='the file to write (normally ~/.config/piano/<hw-serial>/mac-identity.toml)')
    parser.add_argument('--installed', action='store_true', help='the unit has a macOS store already: keep its chip identity')
    args = parser.parse_args()
    text = render(generate(args.installed))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    try:
        fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        sys.exit(f'{args.output}: exists, not overwritten (a unit keeps its identity; move the old file away for a new one)')
    except OSError as error:
        sys.exit(f'{args.output}: not written ({error.strerror})')
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as stream:
            os.fchmod(fd, 0o600)   # whatever the umask
            stream.write(text)
    except OSError as error:
        args.output.unlink(missing_ok=True)   # created above and incomplete
        sys.exit(f'{args.output}: not written ({error.strerror})')
    print(f'wrote {args.output}')


if __name__ == '__main__':
    main()
