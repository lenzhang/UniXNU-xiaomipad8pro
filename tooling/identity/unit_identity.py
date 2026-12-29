#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A unit's Mac identity file (docs/identity.md section 10): one generated identity per tablet, never another device's values.

    ~/.config/piano/<hw-serial>/mac-identity.toml      (mode 0600; never committed, never printed)

    serial-number      = 10 characters: digits and uppercase consonants, Apple's randomized-serial alphabet
    mlb-serial-number  = 17 uppercase letters and digits
    platform-uuid      = a version 4 UUID, uppercase
    rom                = 6 bytes as 12 hex digits: unicast and not locally administered (the first octet's low two bits are 0)
    unique-chip-id     = the ECID, 8 bytes as 16 hex digits, not zero. Only in a file made for a unit without a macOS store: the
                         kernel makes IOPlatformUUID from it, MobileGestalt the UDID, and the key stores wrap with it, so an
                         installed unit keeps the build's (no such line) and a file never changes it later

gen-unit-identity.py writes one and make-piano-adt.py --unit-identity reads it; the formats are defined here once, for both
and for tooling/adt/test-adt-unit-identity.py. A value never appears in a message: a refusal names the file, the key and
the rule."""
import re
import secrets
import string
import uuid
from pathlib import Path

SERIAL_ALPHABET = string.digits + ''.join(c for c in string.ascii_uppercase if c not in 'AEIOU')
MLB_ALPHABET = string.ascii_uppercase + string.digits
ALNUM = re.compile(r'[A-Za-z0-9]+')
UUID = re.compile(r'[0-9A-Fa-f]{8}(-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}')
HEX6 = re.compile(r'[0-9A-Fa-f]{12}')
HEX8 = re.compile(r'[0-9A-Fa-f]{16}')
CHIP = 'unique-chip-id'   # the one key a file may lack


def serial_ok(value):
    """10 or 11 letters and digits: an IOPlatformSerialNumber of either length (make-piano-adt.py --serial-number too)."""
    return isinstance(value, str) and len(value) in (10, 11) and ALNUM.fullmatch(value) is not None


# The key: whether a value is well formed, and the rule a refusal states.
FORMATS = {
    'serial-number': (serial_ok, '10 or 11 letters and digits'),
    'mlb-serial-number': (lambda v: isinstance(v, str) and len(v) == 17 and ALNUM.fullmatch(v) is not None,
                          '17 letters and digits'),
    'platform-uuid': (lambda v: isinstance(v, str) and UUID.fullmatch(v) is not None,
                      'a UUID (8-4-4-4-12 hex digits)'),
    'rom': (lambda v: isinstance(v, str) and HEX6.fullmatch(v) is not None and int(v[:2], 16) & 3 == 0,
            '6 bytes as 12 hex digits, unicast and not locally administered'),
    CHIP: (lambda v: isinstance(v, str) and HEX8.fullmatch(v) is not None and int(v, 16) != 0, '8 bytes as 16 hex digits, not zero'),
}
KEYS = tuple(FORMATS)


def generate(installed=False):
    """New values from the system's cryptographic random source (secrets). INSTALLED: the unit has a macOS store already, made
    under the build's chip identity, and keeps that one."""
    rom = bytearray(secrets.token_bytes(6))
    rom[0] &= 0xFC   # bit 0 clear: unicast; bit 1 clear: not locally administered
    return {
        'serial-number': ''.join(secrets.choice(SERIAL_ALPHABET) for _ in range(10)),
        'mlb-serial-number': ''.join(secrets.choice(MLB_ALPHABET) for _ in range(17)),
        'platform-uuid': str(uuid.UUID(bytes=secrets.token_bytes(16), version=4)).upper(),
        'rom': rom.hex(),
        **({} if installed else {CHIP: f'{1 + secrets.randbelow((1 << 64) - 1):016x}'}),
    }


def render(values):
    """The file's text for VALUES (KEYS order)."""
    header = ('# This unit\'s Mac identity, written once by tooling/identity/gen-unit-identity.py. Private (mode 0600): never\n'
              '# committed, never printed. make-piano-adt.py --unit-identity reads it (docs/identity.md section 10).\n')
    return header + ''.join(f'{key} = "{values[key]}"\n' for key in KEYS if key in values)


def check(table, where):
    """The values of a parsed file: each present (but for CHIP) and well formed, else ValueError naming WHERE, the key and the rule."""
    values = {}
    for key, (well_formed, rule) in FORMATS.items():
        if key not in table:
            if key == CHIP:
                continue
            raise ValueError(f'{where}: {key} is missing')
        if not well_formed(table[key]):
            raise ValueError(f'{where}: {key} is not {rule}')
        values[key] = table[key]
    return values


def parse(text, where):
    """check() over a file's TEXT. A file that is not TOML is refused without the parser's message (it may quote the text)."""
    import tomllib
    try:
        table = tomllib.loads(text)
    except (tomllib.TOMLDecodeError, TypeError):
        raise ValueError(f'{where}: not a TOML file') from None
    return check(table, where)


def load(path):
    """The values of PATH's file. ValueError when it cannot be read or is malformed: the message never carries a value."""
    try:
        text = Path(path).read_text(encoding='utf-8')
    except UnicodeDecodeError:
        raise ValueError(f'{path}: not a UTF-8 text file') from None
    except OSError as error:
        raise ValueError(f'{path}: unreadable ({error.strerror or type(error).__name__})') from None
    return parse(text, path)
