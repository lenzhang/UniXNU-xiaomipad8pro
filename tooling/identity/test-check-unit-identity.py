#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of tooling/identity/check-unit-identity.py: an ADT or unit TOML in, only PASS/FAIL/ABSENT verdict lines out, and
no character of any synthetic serial, MLB, ROM, MAC, UUID or ECID in stdout or stderr on pass or fail. Synthetic ADTs are
built with tooling/adt/boot_args.py (no research tree needed); every value here is an obvious fake."""
import importlib.util
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEVICE = HERE.parents[1]
SCRIPT = HERE / 'check-unit-identity.py'
ORDER = ('udid_version_2', 'has_unique_ecid_not_default', 'has_serial_10', 'has_mlb_17',
         'rom_unicast_ok', 'rom_matches_wifi0', 'fairplay_in_kc')

spec = importlib.util.spec_from_file_location('boot_args', DEVICE / 'tooling/adt/boot_args.py')
boot_args = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boot_args)

SERIAL = 'TESTSERIAL'            # 10 letters and digits
SHARED_SERIAL = 'DVMPIANO001'    # 11 characters: the identity table's shared one
MLB = 'TESTMLB000000000A'        # 17 letters and digits
ROM_OLD = '0c0d0e0f1000'         # unicast, not locally administered (an older unit file's ROM)
WIFI = '0e0d0e0f1000'            # a made-up locally administered unicast Wi-Fi address
ROM_OTHER = '0a0b0c0d0e0f'       # unicast, differs from WIFI
ROM_GROUP = '0d0d0e0f1000'       # multicast (first byte odd)
ROM_ZERO = '000000000000'
ECID = '0123456789abcdef'        # a per-unit ECID
DEFAULT_ECID = '47554e5941480001'
UUID = '00000000-0000-4000-8000-000000000001'
FAIRPLAY = b'com.apple.driver.FairPlayIOKit\0'
FAILURES = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        FAILURES.append(what)


def colons(hex12):
    return ':'.join(hex12[i:i + 2] for i in range(0, 12, 2))


def node(name, props=(), children=()):
    return [[['name', len(name) + 1, name.encode() + b'\0', None]] + [[k, len(v), v, None] for k, v in props], list(children)]


def chip_bytes(hex16):
    """The ADT's unique-chip-id, little-endian as make-piano-adt.py stores it."""
    return int(hex16, 16).to_bytes(8, 'little')


def adt(serial=SERIAL, mlb=MLB, rom=WIFI, wifi=WIFI, chip=ECID, udid=2):
    root_props = []
    if serial is not None:
        root_props.append(('serial-number', serial.encode() + b'\0'))
    if mlb is not None:
        root_props.append(('mlb-serial-number', mlb.encode() + b'\0'))
    chosen = [('name', b'chosen\0')]
    if rom is not None:
        chosen.append(('piano-unit-rom', rom.encode() + b'\0'))
    if wifi is not None:
        chosen.append(('mac-address-wifi0', bytes.fromhex(wifi)))
    if chip is not None:
        chosen.append(('unique-chip-id', chip_bytes(chip) if len(chip) == 16 else bytes(8)))
    product = [('name', b'product\0')]
    if udid is not None:
        product.append(('udid-version', struct.pack('<I', udid)))
    root = node('device-tree', root_props, [node('chosen', chosen[1:]), node('product', product[1:])])
    return boot_args.serialize(root)


def toml_text(serial=SERIAL, mlb=MLB, rom=WIFI, chip=ECID, uuid=UUID, wifi=None):
    rows = [('serial-number', serial), ('mlb-serial-number', mlb), ('platform-uuid', uuid), ('rom', rom)]
    if chip is not None:
        rows.append(('unique-chip-id', chip))
    if wifi is not None:
        rows.append(('wifi-address', wifi))
    return ''.join(f'{key} = "{value}"\n' for key, value in rows)


def run(*args):
    return subprocess.run([sys.executable, str(SCRIPT), *map(str, args)], capture_output=True, text=True)


def verdicts(result):
    lines = result.stdout.splitlines()
    if len(lines) != len(ORDER) or not all(line.split('=', 1)[0] == name for line, name in zip(lines, ORDER)):
        return None
    return dict(line.split('=', 1) for line in lines)


def forms(value):
    out = {value, value.lower(), value.upper()}
    if len(value) == 12 and all(c in '0123456789abcdefABCDEF' for c in value):
        out |= {colons(value.lower()), colons(value.upper())}
    return out


def clean(result, *values):
    """stdout and stderr carry none of VALUES (in hex, lower, upper or colon form)."""
    text = result.stdout + result.stderr
    return all(form not in text for value in values for form in forms(value))


def check_result(result, want, code, values, what):
    got = verdicts(result)
    ok = result.returncode == code and got == want and result.stderr == '' and clean(result, *values)
    check(ok, what)
    if not ok:
        print(f'    rc={result.returncode} verdicts={got} stderr={result.stderr!r}')


def main():
    with tempfile.TemporaryDirectory(prefix='check-identity-') as directory:
        tmp = Path(directory)
        kc = tmp / 'kc'
        kc.write_bytes(b'header ' + FAIRPLAY + b'trailer')
        kc_plain = tmp / 'kc-plain'
        kc_plain.write_bytes(b'header no fairplay trailer')
        wifi_file = tmp / 'wifi-address'
        wifi_file.write_text(colons(WIFI) + '\n')
        env = tmp / 'env'
        env.write_text(f'PIANO_SERIAL=a1b2c3d4\nexport PIANO_WIFI_ADDRESS={colons(WIFI)}\nPIANO_DEFAULT_ECID={ECID}\n')
        adt_file, adt_bad, adt_mismatch, adt_group, adt_zero = (tmp / f'{name}.adt' for name in
                                                                ('good', 'bad', 'mismatch', 'group', 'zero'))
        adt_file.write_bytes(adt())
        adt_bad.write_bytes(adt(serial=SHARED_SERIAL, mlb='TESTMLB000000000', rom=ROM_GROUP, wifi=ROM_GROUP,
                                chip=DEFAULT_ECID, udid=1))
        adt_mismatch.write_bytes(adt(rom=ROM_OTHER, wifi=WIFI))
        adt_group.write_bytes(adt(rom=ROM_GROUP, wifi=ROM_GROUP))
        adt_zero.write_bytes(adt(rom=ROM_ZERO, wifi=WIFI))
        values = (SERIAL, SHARED_SERIAL, MLB, ROM_OLD, WIFI, ROM_OTHER, ROM_GROUP, ROM_ZERO, ECID, DEFAULT_ECID, UUID)

        # A good ADT with a locally administered Wi-Fi MAC as ROM (the alignment), a per-unit ECID, UDID v2 and FairPlay in KC.
        r = run(adt_file, '--kc', kc)
        check_result(r, {name: 'PASS' for name in ORDER}, 0, values,
                     'good ADT: all seven verdicts PASS, exit 0, no value in stdout/stderr')
        # Every failure shape in one ADT: shared 11-character serial, 16-char MLB, multicast ROM, default ECID, UDID v1.
        r = run(adt_bad)
        check_result(r, {'udid_version_2': 'FAIL', 'has_unique_ecid_not_default': 'FAIL', 'has_serial_10': 'FAIL',
                         'has_mlb_17': 'FAIL', 'rom_unicast_ok': 'FAIL', 'rom_matches_wifi0': 'PASS',
                         'fairplay_in_kc': 'ABSENT'}, 1, values,
                     'bad ADT: each broken rule is FAIL, no --kc is ABSENT, exit 1, no value echoed')
        # Older ROM with bit 1 clear still passes the unicast rule and matches the same Wi-Fi bytes.
        old = tmp / 'old.adt'
        old.write_bytes(adt(rom=ROM_OLD, wifi=ROM_OLD))
        r = run(old)
        check_result(r, {**{name: 'PASS' for name in ORDER}, 'fairplay_in_kc': 'ABSENT'}, 0, values,
                     'old globally administered ROM still passes (backward compatibility)')
        # ROM differs from mac-address-wifi0: only rom_matches_wifi0 fails.
        r = run(adt_mismatch, '--kc', kc_plain)
        check_result(r, {'udid_version_2': 'PASS', 'has_unique_ecid_not_default': 'PASS', 'has_serial_10': 'PASS',
                         'has_mlb_17': 'PASS', 'rom_unicast_ok': 'PASS', 'rom_matches_wifi0': 'FAIL',
                         'fairplay_in_kc': 'FAIL'}, 1, values,
                     'ROM mismatch and KC without FairPlay: two FAILs, exit 1, no value echoed')
        # Multicast and all-zero ROMs fail the unicast rule; mismatches fail the match.
        r = run(adt_group)
        check_result(r, {'udid_version_2': 'PASS', 'has_unique_ecid_not_default': 'PASS', 'has_serial_10': 'PASS',
                         'has_mlb_17': 'PASS', 'rom_unicast_ok': 'FAIL', 'rom_matches_wifi0': 'PASS',
                         'fairplay_in_kc': 'ABSENT'}, 1, values, 'multicast ROM: rom_unicast_ok FAIL')
        r = run(adt_zero)
        check_result(r, {'udid_version_2': 'PASS', 'has_unique_ecid_not_default': 'PASS', 'has_serial_10': 'PASS',
                         'has_mlb_17': 'PASS', 'rom_unicast_ok': 'FAIL', 'rom_matches_wifi0': 'FAIL',
                         'fairplay_in_kc': 'ABSENT'}, 1, values, 'all-zero ROM: unicast rule and match FAIL')
        # A custom --default-ecid equal to the unit's ECID makes has_unique_ecid_not_default fail; another default passes.
        r = run(adt_file, '--default-ecid', ECID, '--kc', kc)
        check_result(r, {**{name: 'PASS' for name in ORDER}, 'has_unique_ecid_not_default': 'FAIL'}, 1, values,
                     '--default-ecid equal to the ECID: has_unique_ecid_not_default FAIL, value not echoed')
        r = run(adt_file, '--default-ecid', 'ffffffffffffffff', '--kc', kc)
        check_result(r, {name: 'PASS' for name in ORDER}, 0, values, 'another --default-ecid passes')
        # Absent properties: udid-version, MLB and ROM are ABSENT, not FAIL.
        absent = tmp / 'absent.adt'
        absent.write_bytes(adt(mlb=None, rom=None, wifi=None, udid=None))
        r = run(absent)
        check_result(r, {'udid_version_2': 'ABSENT', 'has_unique_ecid_not_default': 'PASS', 'has_serial_10': 'PASS',
                         'has_mlb_17': 'ABSENT', 'rom_unicast_ok': 'ABSENT', 'rom_matches_wifi0': 'ABSENT',
                         'fairplay_in_kc': 'ABSENT'}, 0, values, 'absent properties are ABSENT (exit 0 when none FAIL)')
        # A unit TOML (mac-identity.toml): no ADT verdicts, no Wi-Fi source unless given.
        toml_file = tmp / 'mac-identity.toml'
        toml_file.write_text(toml_text())
        r = run(toml_file)
        check_result(r, {'udid_version_2': 'ABSENT', 'has_unique_ecid_not_default': 'PASS', 'has_serial_10': 'PASS',
                         'has_mlb_17': 'PASS', 'rom_unicast_ok': 'PASS', 'rom_matches_wifi0': 'ABSENT',
                         'fairplay_in_kc': 'ABSENT'}, 0, values,
                     'unit TOML: five PASS, ADT/wifi/kc ABSENT, exit 0, no value echoed')
        # The env file supplies the Wi-Fi address and the default ECID (the unit's ECID equals it -> FAIL).
        r = run(toml_file, '--env', env)
        check_result(r, {'udid_version_2': 'ABSENT', 'has_unique_ecid_not_default': 'FAIL', 'has_serial_10': 'PASS',
                         'has_mlb_17': 'PASS', 'rom_unicast_ok': 'PASS', 'rom_matches_wifi0': 'PASS',
                         'fairplay_in_kc': 'ABSENT'}, 1, values,
                     '--env supplies the Wi-Fi match and default ECID, no value echoed')
        # --wifi-address-file matches or differs; the installer identity.toml carries wifi-address itself.
        r = run(toml_file, '--wifi-address-file', wifi_file)
        check_result(r, {'udid_version_2': 'ABSENT', 'has_unique_ecid_not_default': 'PASS', 'has_serial_10': 'PASS',
                         'has_mlb_17': 'PASS', 'rom_unicast_ok': 'PASS', 'rom_matches_wifi0': 'PASS',
                         'fairplay_in_kc': 'ABSENT'}, 0, values, '--wifi-address-file supplies the Wi-Fi match')
        installer = tmp / 'identity.toml'
        installer.write_text(toml_text(wifi=WIFI))
        r = run(installer, '--kc', kc)
        check_result(r, {**{name: 'PASS' for name in ORDER}, 'udid_version_2': 'ABSENT'}, 0, values,
                     'installer identity.toml: wifi-address matches rom, FairPlay PASS, UDID ABSENT')
        # A broken TOML: only verdicts, no value (also not in an error message).
        broken = tmp / 'broken.toml'
        broken.write_text(f'serial-number = "{SERIAL}\nmlb-serial-number = "{MLB}"\nrom = "{WIFI}"\n')
        r = run(broken, '--kc', kc)
        check_result(r, {'udid_version_2': 'ABSENT', 'has_unique_ecid_not_default': 'ABSENT', 'has_serial_10': 'ABSENT',
                         'has_mlb_17': 'ABSENT', 'rom_unicast_ok': 'ABSENT', 'rom_matches_wifi0': 'ABSENT',
                         'fairplay_in_kc': 'PASS'}, 1, values, 'broken TOML: verdicts only, exit 1, no value in message')
        # Malformed values in a TOML: FAIL, never echoed.
        bad_toml = tmp / 'bad.toml'
        bad_toml.write_text(toml_text(serial=SHARED_SERIAL, mlb='TESTMLB-000000000A', rom=ROM_GROUP, chip='0' * 16))
        r = run(bad_toml)
        check_result(r, {'udid_version_2': 'ABSENT', 'has_unique_ecid_not_default': 'FAIL', 'has_serial_10': 'FAIL',
                         'has_mlb_17': 'FAIL', 'rom_unicast_ok': 'FAIL', 'rom_matches_wifi0': 'ABSENT',
                         'fairplay_in_kc': 'ABSENT'}, 1, values,
                     'malformed TOML values: FAIL, no value echoed')
        # An unreadable KC: fairplay_in_kc FAIL, no message.
        r = run(adt_file, '--kc', tmp / 'no-such-kc')
        check_result(r, {**{name: 'PASS' for name in ORDER}, 'fairplay_in_kc': 'FAIL'}, 1, values,
                     'missing KC: fairplay_in_kc FAIL, verdicts only')

    print(f'\n{"PASS" if not FAILURES else "FAIL"}: {len(FAILURES)} failure(s)')
    return 1 if FAILURES else 0


if __name__ == '__main__':
    sys.exit(main())
