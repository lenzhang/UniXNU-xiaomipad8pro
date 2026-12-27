#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A unit's Mac identity file (docs/identity.md section 10): one generated identity per tablet, never another device's values.

    ~/.config/piano/<hw-serial>/mac-identity.toml      (mode 0600; never committed, never printed)

    serial-number      = 10 characters: digits and uppercase consonants, Apple's randomized-serial alphabet
    mlb-serial-number  = 17 uppercase letters and digits
    platform-uuid      = a version 4 UUID, uppercase
    rom                = 6 bytes as 12 hex digits: a non-zero unicast address (the first octet even; locally administered, bit 1
                         set, is allowed: a unit's Wi-Fi address is, and /chosen piano-unit-rom may equal mac-address-wifi0)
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
DEFAULT_ECID = '47554e5941480001'   # the build's shared chip identity (make-piano-adt.py --unique-chip-id's default)
SHARED_WIFI_PREFIX = bytes.fromhex('025049414e')   # the retired shared Wi-Fi constants 4e:01..4e:04 (configs/k273-adt.toml)


def serial_ok(value):
    """10 or 11 letters and digits: an IOPlatformSerialNumber of either length (make-piano-adt.py --serial-number too)."""
    return isinstance(value, str) and len(value) in (10, 11) and ALNUM.fullmatch(value) is not None


def rom_ok(value):
    """6 bytes as 12 hex digits, a non-zero unicast address: first octet even (bit 1 may be set: locally administered)."""
    return isinstance(value, str) and HEX6.fullmatch(value) is not None and int(value[:2], 16) & 1 == 0 and int(value, 16) != 0


def mac_bytes(value):
    """The six bytes of an address written as 12 hex digits or six colon-separated hex pairs, or None when malformed."""
    if not isinstance(value, str):
        return None
    text = value.strip()
    if ':' in text:
        parts = text.split(':')
        if len(parts) != 6 or not all(len(part) == 2 and re.fullmatch(r'[0-9A-Fa-f]{2}', part) for part in parts):
            return None
        return bytes(int(part, 16) for part in parts)
    if HEX6.fullmatch(text):
        return bytes.fromhex(text)
    return None


def shared_wifi_constant(raw):
    """True for one of the retired shared Wi-Fi constants 02:50:49:41:4e:01..04."""
    return len(raw) == 6 and raw[:5] == SHARED_WIFI_PREFIX and 1 <= raw[5] <= 4


def unit_wifi_ok(raw):
    """A unit's Wi-Fi address: six bytes, unicast, not all zero, not a retired shared constant."""
    return len(raw) == 6 and not raw[0] & 1 and any(raw) and not shared_wifi_constant(raw)


# The key: whether a value is well formed, and the rule a refusal states.
FORMATS = {
    'serial-number': (serial_ok, '10 or 11 letters and digits'),
    'mlb-serial-number': (lambda v: isinstance(v, str) and len(v) == 17 and ALNUM.fullmatch(v) is not None,
                          '17 letters and digits'),
    'platform-uuid': (lambda v: isinstance(v, str) and UUID.fullmatch(v) is not None,
                      'a UUID (8-4-4-4-12 hex digits)'),
    'rom': (rom_ok, '6 bytes as 12 hex digits, unicast (first byte even) and not zero'),
    CHIP: (lambda v: isinstance(v, str) and HEX8.fullmatch(v) is not None and int(v, 16) != 0, '8 bytes as 16 hex digits, not zero'),
}
KEYS = tuple(FORMATS)


def new_chip(exclude=()):
    """A fresh per-unit ECID: 8 bytes as 16 lowercase hex digits, not zero and not one of EXCLUDE (integers)."""
    while True:
        chip = 1 + secrets.randbelow((1 << 64) - 1)
        if chip not in exclude:
            return f'{chip:016x}'


def new_rom():
    """A made-up ROM: 6 bytes, unicast and locally administered (bit 1 set), not zero."""
    rom = bytearray(secrets.token_bytes(6))
    rom[0] = rom[0] & 0xFC | 0x02   # bit 0 clear: unicast; bit 1 set: locally administered (made up, not assigned)
    return rom.hex()


def generate(installed=False, rom=None):
    """New values from the system's cryptographic random source (secrets). INSTALLED: the unit has a macOS store already, made
    under the build's chip identity, and keeps that one. ROM: the aligned Wi-Fi address (12 hex digits) when given, else a
    fresh made-up unicast address."""
    if rom is not None and not rom_ok(rom):
        raise ValueError('rom is not 6 bytes as 12 hex digits, unicast (first byte even) and not zero')
    return {
        'serial-number': ''.join(secrets.choice(SERIAL_ALPHABET) for _ in range(10)),
        'mlb-serial-number': ''.join(secrets.choice(MLB_ALPHABET) for _ in range(17)),
        'platform-uuid': str(uuid.UUID(bytes=secrets.token_bytes(16), version=4)).upper(),
        'rom': rom.lower() if rom is not None else new_rom(),
        **({} if installed else {CHIP: new_chip(exclude=(int(DEFAULT_ECID, 16),))}),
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
