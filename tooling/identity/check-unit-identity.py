#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Non-PII pre-release identity verifier: an ADT or a unit TOML in, only boolean/enum verdicts out.

    tooling/identity/check-unit-identity.py INPUT [--kc KC] [--env ENV] [--default-ecid HEX]
                                              [--wifi-address-file FILE]

INPUT is a built ADT (binary Apple device tree) or a unit TOML (mac-identity.toml, or the installer's identity.toml with its
wifi-address). It prints exactly these lines, in this order, and nothing else (stdout and stderr); no serial, MLB, ROM, MAC,
UUID or ECID character from the input is ever echoed on a pass or a fail:

    udid_version_2=PASS|FAIL|ABSENT              /product udid-version = 2 (ADT only; a TOML has no ADT)
    has_unique_ecid_not_default=PASS|FAIL|ABSENT 8-byte unique-chip-id, not zero, not the build's shared default
    has_serial_10=PASS|FAIL|ABSENT               root serial-number is exactly 10 letters and digits (Apple's randomized form)
    has_mlb_17=PASS|FAIL|ABSENT                  root mlb-serial-number is 17 letters and digits
    rom_unicast_ok=PASS|FAIL|ABSENT              6-byte unicast (first byte even), non-zero ROM: locally administered is OK
    rom_matches_wifi0=PASS|FAIL|ABSENT           ROM equals /chosen mac-address-wifi0 (or TOML wifi-address / env)
    fairplay_in_kc=PASS|FAIL|ABSENT              --kc carries com.apple.driver.FairPlayIOKit (ABSENT without --kc)

PASS: the rule holds. FAIL: the value is present (or the source was given) and breaks it. ABSENT: the property/key or optional
source is missing. Exit status: 0 when no verdict is FAIL (and INPUT parsed), 1 otherwise.

--default-ecid HEX: the build's shared chip identity to compare against (default 47554e5941480001; ADT bytes are read
little-endian as the generator stores them). --env FILE: a shell-style KEY=VALUE unit env file; PIANO_WIFI_ADDRESS (or
PIANO_WIFI_MAC / WIFI_ADDRESS) is a fallback Wi-Fi address for rom_matches_wifi0 when INPUT is a TOML without wifi-address,
and PIANO_DEFAULT_ECID (or PIANO_DEFAULT_UNIQUE_CHIP_ID) a fallback default ECID. --wifi-address-file FILE: explicit fallback
Wi-Fi address. None of these values is printed."""
import argparse
import importlib.util
import re
import struct
import sys
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:   # Python 3.10
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib

HERE = Path(__file__).resolve().parent
DEVICE = HERE.parents[1]
sys.path.insert(0, str(HERE))
from unit_identity import DEFAULT_ECID, mac_bytes  # noqa: E402

ORDER = ('udid_version_2', 'has_unique_ecid_not_default', 'has_serial_10', 'has_mlb_17',
         'rom_unicast_ok', 'rom_matches_wifi0', 'fairplay_in_kc')
PASS, FAIL, ABSENT = 'PASS', 'FAIL', 'ABSENT'
ALNUM = re.compile(r'[A-Za-z0-9]+')
HEX12 = re.compile(r'[0-9A-Fa-f]{12}')
HEX16 = re.compile(r'[0-9A-Fa-f]{16}')
FAIRPLAY = (b'com.apple.driver.FairPlayIOKit', b'FairPlayIOKit\0')
MISSING = object()


def adt_parse_tree():
    """adt-dump.py's parse_tree (the repository's one ADT reader)."""
    spec = importlib.util.spec_from_file_location('adt_dump', DEVICE / 'tooling/adt/adt-dump.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.parse_tree


def load_input(path):
    """('toml', table) or ('adt', tree); raises OSError or ValueError when neither."""
    data = Path(path).read_bytes()
    if b'\0' not in data:
        try:
            table = tomllib.loads(data.decode('utf-8'))
        except (UnicodeDecodeError, tomllib.TOMLDecodeError):
            table = None
        if isinstance(table, dict):
            return 'toml', table
    return 'adt', adt_parse_tree()(data)


def child(children, name):
    for node in children:
        if dict(node[0]).get('name', b'').rstrip(b'\0') == name.encode():
            return node
    return None


def from_toml(table):
    return {'kind': 'toml', 'serial': table.get('serial-number', MISSING),
            'mlb': table.get('mlb-serial-number', MISSING), 'rom': table.get('rom', MISSING),
            'chip': table.get('unique-chip-id', MISSING), 'udid': MISSING,
            'wifi': table.get('wifi-address', table.get('mac-address-wifi0', MISSING))}


def from_adt(tree):
    root = dict(tree[0])
    chosen = child(tree[1], 'chosen')
    product = child(tree[1], 'product')
    chosen_props = dict(chosen[0]) if chosen else {}
    product_props = dict(product[0]) if product else {}
    return {'kind': 'adt', 'serial': root.get('serial-number', MISSING),
            'mlb': root.get('mlb-serial-number', MISSING),
            'rom': chosen_props.get('piano-unit-rom', MISSING),
            'chip': chosen_props.get('unique-chip-id', MISSING),
            'udid': product_props.get('udid-version', MISSING),
            'wifi': chosen_props.get('mac-address-wifi0', MISSING)}


def text_of(value):
    """A property/value as text, or MISSING when absent; never printed."""
    if value is MISSING or value is None:
        return MISSING
    if isinstance(value, bytes):
        return value.rstrip(b'\0').decode('latin-1')
    if isinstance(value, str):
        return value
    return str(value)


def rom_bytes(value):
    """MISSING when absent, None when malformed, else the six bytes."""
    if value is MISSING or value is None:
        return MISSING
    if isinstance(value, bytes):
        text = value.rstrip(b'\0').decode('latin-1')
        if len(text) == 12 and HEX12.fullmatch(text):
            return bytes.fromhex(text)
        if len(value) == 6:
            return bytes(value)
        return None
    if isinstance(value, str) and HEX12.fullmatch(value):
        return bytes.fromhex(value)
    return None


def address_bytes(value):
    """MISSING when absent, None when malformed, else the six bytes (12 hex or colon-separated pairs)."""
    if value is MISSING or value is None:
        return MISSING
    if isinstance(value, bytes):
        if len(value) == 6:
            return bytes(value)
        value = value.rstrip(b'\0').decode('latin-1')
    if isinstance(value, str):
        return mac_bytes(value)
    return None


def verdict_chip(value, default):
    if value is MISSING or value is None:
        return ABSENT
    if isinstance(value, bytes):
        if len(value) != 8:
            return FAIL
        numbers = (int.from_bytes(value, 'little'), int.from_bytes(value, 'big'))
    elif isinstance(value, str):
        text = value.strip()
        text = text[2:] if text.lower().startswith('0x') else text
        if not HEX16.fullmatch(text):
            return FAIL
        numbers = (int(text, 16),)
    elif isinstance(value, int):
        numbers = (value,)
    else:
        return FAIL
    return PASS if all(n and n != default for n in numbers) else FAIL


def verdict_serial(value):
    text = text_of(value)
    if text is MISSING:
        return ABSENT
    return PASS if len(text) == 10 and ALNUM.fullmatch(text) else FAIL


def verdict_mlb(value):
    text = text_of(value)
    if text is MISSING:
        return ABSENT
    return PASS if len(text) == 17 and ALNUM.fullmatch(text) else FAIL


def verdict_rom_unicast(value):
    raw = rom_bytes(value)
    if raw is MISSING:
        return ABSENT
    if raw is None:
        return FAIL
    return PASS if not raw[0] & 1 and any(raw) else FAIL


def verdict_rom_matches(value, wifi):
    rom = rom_bytes(value)
    if rom is MISSING or wifi is MISSING:
        return ABSENT
    if rom is None or wifi is None:
        return FAIL
    return PASS if rom == wifi else FAIL


def verdict_udid(value):
    if value is MISSING or value is None:
        return ABSENT
    if isinstance(value, bytes):
        if len(value) == 4:
            return PASS if struct.unpack('<I', value)[0] == 2 else FAIL
        try:
            text = value.rstrip(b'\0').decode('ascii')
        except UnicodeDecodeError:
            return FAIL
        return PASS if text == '2' else FAIL
    if isinstance(value, str):
        return PASS if value.rstrip('\0') == '2' else FAIL
    if isinstance(value, int):
        return PASS if value == 2 else FAIL
    return FAIL


def read_env(path):
    """A shell-style KEY=VALUE file as a dict; an unreadable file is empty."""
    try:
        text = Path(path).read_text(encoding='utf-8')
    except (OSError, UnicodeDecodeError):
        return {}
    values = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        if line.startswith('export '):
            line = line[7:].lstrip()
        key, sep, value = line.partition('=')
        if not sep:
            continue
        value = value.strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in '"\'':
            value = value[1:-1]
        values[key.strip()] = value
    return values


def parse_ecid(text):
    if text is None:
        return int(DEFAULT_ECID, 16)
    value = text.strip()
    value = value[2:] if value.lower().startswith('0x') else value
    return int(value, 16) if re.fullmatch(r'[0-9A-Fa-f]{1,16}', value) else None


def kc_has_fairplay(path):
    """True when KC carries the FairPlayIOKit identifier; unreadable is False (never a value in a message)."""
    overlap = max(len(marker) for marker in FAIRPLAY) - 1
    tail = b''
    try:
        with Path(path).open('rb') as stream:
            while chunk := stream.read(4 << 20):
                block = tail + chunk
                if any(marker in block for marker in FAIRPLAY):
                    return True
                tail = block[-overlap:]
    except OSError:
        return False
    return False


def fallback_wifi(explicit, env):
    """(found, bytes or None) from --wifi-address-file / --env; explicit wins."""
    if explicit is not None:
        try:
            text = Path(explicit).read_text(encoding='utf-8').strip()
        except (OSError, UnicodeDecodeError):
            return True, None
        return True, mac_bytes(text)
    for key in ('PIANO_WIFI_ADDRESS', 'PIANO_WIFI_MAC', 'WIFI_ADDRESS'):
        if key in env:
            return True, mac_bytes(env[key])
    return False, MISSING


def verdicts(model, default, kc, wifi_fallback=MISSING):
    if model is None:
        out = {name: ABSENT for name in ORDER}
        out['fairplay_in_kc'] = ABSENT if kc is None else (PASS if kc_has_fairplay(kc) else FAIL)
        return out
    wifi = address_bytes(model['wifi'])
    if wifi is MISSING and wifi_fallback is not MISSING:
        wifi = wifi_fallback
    return {
        'udid_version_2': verdict_udid(model['udid']),
        'has_unique_ecid_not_default': verdict_chip(model['chip'], default),
        'has_serial_10': verdict_serial(model['serial']),
        'has_mlb_17': verdict_mlb(model['mlb']),
        'rom_unicast_ok': verdict_rom_unicast(model['rom']),
        'rom_matches_wifi0': verdict_rom_matches(model['rom'], wifi),
        'fairplay_in_kc': ABSENT if kc is None else (PASS if kc_has_fairplay(kc) else FAIL),
    }


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('input', type=Path, help='an ADT file or a unit TOML')
    p.add_argument('--kc', type=Path, help='kernel collection to check for FairPlayIOKit')
    p.add_argument('--env', type=Path, help='a unit KEY=VALUE env file (fallback Wi-Fi address / default ECID)')
    p.add_argument('--default-ecid', help='the build shared chip identity in hex (default 47554e5941480001)')
    p.add_argument('--wifi-address-file', type=Path, help='fallback unit Wi-Fi address for a TOML without wifi-address')
    a = p.parse_args()
    env = read_env(a.env) if a.env else {}
    default = parse_ecid(a.default_ecid) if a.default_ecid is not None else None
    if default is None:
        for key in ('PIANO_DEFAULT_ECID', 'PIANO_DEFAULT_UNIQUE_CHIP_ID', 'DEFAULT_ECID'):
            if key in env:
                default = parse_ecid(env[key])
                break
    if default is None:
        default = int(DEFAULT_ECID, 16)
    found, wifi = fallback_wifi(a.wifi_address_file, env)
    try:
        kind, raw = load_input(a.input)
        model = from_adt(raw) if kind == 'adt' else from_toml(raw)
        parsed = True
    except (OSError, ValueError):
        model, parsed = None, False
    result = verdicts(model, default, a.kc, wifi if found else MISSING)
    for name in ORDER:
        print(f'{name}={result[name]}')
    return 0 if parsed and all(result[name] != FAIL for name in ORDER) else 1


if __name__ == '__main__':
    sys.exit(main())
