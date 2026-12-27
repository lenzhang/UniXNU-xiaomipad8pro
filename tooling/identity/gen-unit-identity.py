#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Write ONE unit's Mac identity file (docs/identity.md section 10).

    tooling/identity/gen-unit-identity.py [--installed] [--align-rom-to-wifi] [--wifi-address-file FILE] OUT.toml
    tooling/identity/gen-unit-identity.py --upgrade-ecid-and-rom --i-understand-new-keychain
                                          [--wifi-address-file FILE] OUT.toml

OUT.toml is normally ~/.config/piano/<hw-serial>/mac-identity.toml, the unit being the 8-hex ABL serial a build passes as
PIANO_HW_SERIAL: tooling/k27/build-native-image.sh hands the file to make-piano-adt.py --unit-identity when it exists, and
builds the ADT it always built without it. The values (unit_identity.py has the formats) are a new identity for this
unit from the system's cryptographic random source, never another device's.

The file is created with mode 0600 and never overwritten: a unit keeps the identity it signed in with (an existing file is
refused). The only output is "wrote OUT": the values are never printed. Keep a copy with the unit's records; without the
file the next image has no unit identity.

--installed: the unit runs macOS already and never had a file. Its keychain items are wrapped under the build's chip identity, so
the file leaves that out and the unit keeps the one it has.

--align-rom-to-wifi: the new file's rom is the unit's Wi-Fi address (the default FILE is private/wifi-address in the checkout,
one line of six colon-separated hex pairs; --wifi-address-file names another), as /chosen piano-unit-rom may equal
/chosen mac-address-wifi0 (docs/identity.md section 10). It is a locally administered unicast MAC, which rom now accepts.

--upgrade-ecid-and-rom: for an existing file (a unit that already runs macOS): replace rom with the unit's Wi-Fi address and
unique-chip-id with a fresh per-unit ECID, keeping serial-number, mlb-serial-number and platform-uuid verbatim. Changing
unique-chip-id makes the keychain start a fresh AppleKeyStore wrapping key on the next clean login, so it is refused unless
--i-understand-new-keychain is also passed; a warning on stderr says so. The file is rewritten in place (mode 0600) and no
value is printed."""
import argparse
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from unit_identity import (CHIP, DEFAULT_ECID, check, generate, load, mac_bytes, new_chip, render,  # noqa: E402
                           unit_wifi_ok)

DEVICE = Path(__file__).resolve().parents[2]
DEFAULT_WIFI = DEVICE / 'private/wifi-address'
UPGRADE_WARNING = ('warning: changing unique-chip-id starts a fresh AppleKeyStore wrapping key on next clean login; '
                   'serial-number and mlb-serial-number are kept\n')


def wifi_rom(path):
    """The Wi-Fi address of PATH as 12 lowercase hex digits (a ROM to align); the value never appears in a message."""
    try:
        text = path.read_text(encoding='utf-8').strip()
    except OSError as error:
        raise SystemExit(f'{path}: {error.strerror or type(error).__name__}') from None
    raw = mac_bytes(text)
    if raw is None or not unit_wifi_ok(raw):
        raise SystemExit(f'{path}: not a unit Wi-Fi address (six hex pairs separated by colons, unicast, not zeros, '
                         'not a retired shared constant)')
    return raw.hex()


def create(args):
    rom = wifi_rom(args.wifi_address_file or DEFAULT_WIFI) if args.align_rom_to_wifi else None
    try:
        text = render(generate(args.installed, rom=rom))
    except ValueError as error:
        sys.exit(f'{args.output}: {error}')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    try:
        fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        sys.exit(f'{args.output}: exists, not overwritten (a unit keeps its identity; move the old file away for a new one, '
                 'or --upgrade-ecid-and-rom updates its rom and unique-chip-id in place)')
    except OSError as error:
        sys.exit(f'{args.output}: not written ({error.strerror})')
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as stream:
            os.fchmod(fd, 0o600)   # whatever the umask
            stream.write(text)
    except OSError as error:
        args.output.unlink(missing_ok=True)   # created above and incomplete
        sys.exit(f'{args.output}: not written ({error.strerror})')


def upgrade(args):
    if not args.i_understand_new_keychain:
        sys.exit('--upgrade-ecid-and-rom needs --i-understand-new-keychain: changing unique-chip-id starts a fresh '
                 'AppleKeyStore wrapping key on next clean login')
    try:
        old = load(args.output)
    except ValueError as error:
        sys.exit(str(error))
    rom = wifi_rom(args.wifi_address_file or DEFAULT_WIFI)
    exclude = {int(DEFAULT_ECID, 16)}
    if CHIP in old:
        exclude.add(int(old[CHIP], 16))
    values = check({**old, 'rom': rom, CHIP: new_chip(exclude)}, str(args.output))
    text = render(values)
    temporary = args.output.with_name(f'.{args.output.name}.{os.getpid()}.new')
    try:
        fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except OSError as error:
        sys.exit(f'{args.output}: not written ({error.strerror})')
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as stream:
            os.fchmod(fd, 0o600)   # whatever the umask
            stream.write(text)
        os.replace(temporary, args.output)
    except OSError as error:
        temporary.unlink(missing_ok=True)
        sys.exit(f'{args.output}: not written ({error.strerror})')
    sys.stderr.write(UPGRADE_WARNING)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('output', type=Path, help='the file to write (normally ~/.config/piano/<hw-serial>/mac-identity.toml)')
    parser.add_argument('--installed', action='store_true', help='the unit has a macOS store already: keep its chip identity')
    parser.add_argument('--align-rom-to-wifi', action='store_true',
                        help='write rom equal to the unit Wi-Fi address (as /chosen mac-address-wifi0 is)')
    parser.add_argument('--wifi-address-file', type=Path,
                        help='the unit Wi-Fi address (one line, six colon-separated hex pairs; default private/wifi-address)')
    parser.add_argument('--upgrade-ecid-and-rom', action='store_true',
                        help='existing file: replace rom (Wi-Fi aligned) and unique-chip-id, keeping serial-number and '
                             'mlb-serial-number; needs --i-understand-new-keychain')
    parser.add_argument('--i-understand-new-keychain', action='store_true',
                        help='with --upgrade-ecid-and-rom: a new unique-chip-id starts a fresh AppleKeyStore wrapping key')
    args = parser.parse_args()
    if args.upgrade_ecid_and_rom:
        upgrade(args)
    else:
        create(args)
    print(f'wrote {args.output}')


if __name__ == '__main__':
    main()
