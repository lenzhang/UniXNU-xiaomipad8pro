# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/identity.py.
# Changed: a text file with this repository's Mac identity (tooling/identity/unit_identity.py), and the tablet's own radio addresses.
"""This tablet's identity on the ESP: chip identity, Mac serial number, MLB and ROM, and the addresses of its radios.

Invariant: changing the chip identity invalidates all Apple-side state tied to this tablet (IOPlatformUUID, keychain, Bluetooth link
keys), so an update and a reinstall of macOS keep the file the ESP holds.

A release carries none of these values: its device tree has placeholders, and device_tree.py puts this file's values in when macOS
is installed. Nothing here is printed, and a refusal names the key and the rule, never the value."""
import re
import secrets
import sys
import tomllib

from board import REPO

sys.path.insert(0, str(REPO / 'tooling/identity'))
import unit_identity  # noqa: E402

FILE = 'EFI/UniXNU/identity.toml'
CHIP, WIFI, BLUETOOTH = 'unique-chip-id', 'wifi-address', 'bluetooth-address'
KEYS = (*unit_identity.KEYS, WIFI, BLUETOOTH)   # unit_identity.KEYS already ends with CHIP
_HEX = re.compile(r'[0-9a-f]+')


def _address_ok(value):
    return isinstance(value, str) and len(value) == 12 and bool(_HEX.fullmatch(value)) and not int(value[:2], 16) & 1 and bool(int(value, 16))


def load(data):
    """The values of an identity file's bytes; ValueError for one that is not whole."""
    try:
        table = tomllib.loads(data.decode('ascii'))
    except (UnicodeDecodeError, tomllib.TOMLDecodeError):
        raise ValueError('not an identity file') from None
    values = unit_identity.check(table, FILE)
    chip = table.get(CHIP)
    if not (isinstance(chip, str) and len(chip) == 16 and _HEX.fullmatch(chip) and int(chip, 16)):
        raise ValueError(f'{FILE}: {CHIP} is not 8 bytes as 16 hex digits, not all zero')
    for key in (WIFI, BLUETOOTH):
        if not _address_ok(table.get(key)):
            raise ValueError(f'{FILE}: {key} is not a unicast address as 12 hex digits')
    return dict(values, **{key: table[key] for key in (CHIP, WIFI, BLUETOOTH)})


def render(values):
    text = ('# This tablet\'s identity, made when macOS was first installed. Private. Updates and a reinstall of macOS keep it.\n' +
            ''.join(f'{key} = "{values[key]}"\n' for key in KEYS)).encode()
    if load(text) != values:
        raise ValueError('incomplete identity')
    return text


def random_address():
    """A locally administered unicast address."""
    raw = bytearray(secrets.token_bytes(6))
    raw[0] = raw[0] & 0xfc | 2
    return raw.hex()


def random_chip():
    """A fresh chip identity: 8 bytes as 16 lowercase hex digits, neither zero nor the shared default in either byte order."""
    default = int(unit_identity.DEFAULT_ECID, 16)
    while True:
        chip = secrets.token_bytes(8)
        if any(chip) and int.from_bytes(chip, 'big') != default and int.from_bytes(chip, 'little') != default:
            return chip.hex()


def generate(wifi=None, bluetooth=None):
    """A new identity. WIFI, BLUETOOTH: the addresses the tablet left the factory with, where it has them. ROM is the
    Wi-Fi address, as /chosen piano-unit-rom equals /chosen mac-address-wifi0 (docs/identity.md section 10)."""
    chip = random_chip()
    wifi = wifi or random_address()
    return render(dict(unit_identity.generate(rom=wifi.lower()), **{CHIP: chip, WIFI: wifi,
                                                                    BLUETOOTH: bluetooth or random_address()}))
