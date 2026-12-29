#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""kit-gate.py KIT [--sealed]: the kit's unit identity, kernel collection and GPU userland belong together (host only).

The composed forward kernel.macho.adt must carry a per-unit identity: tooling/identity/check-unit-identity.py's
udid_version_2, has_unique_ecid_not_default, has_serial_10, has_mlb_17, rom_unicast_ok and rom_matches_wifi0 all PASS (a
shared-identity kit is refused). A collection refuses a GPU plugin of another submit ABI, and the pad then has no login window. So:
the plugin the userland layer installs is the one in KIT/metal, and the binaries of the two sides name the same ABI. --sealed: the
files read here are the sealed ones. The installer runs the kit's own copy before its first tablet command. Exit 3: they do not
match."""
import hashlib
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
IDENTITY_VERDICTS = ('udid_version_2', 'has_unique_ecid_not_default', 'has_serial_10', 'has_mlb_17',
                     'rom_unicast_ok', 'rom_matches_wifi0')


def sha256(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def one(kit, pattern):
    found = list(kit.glob(pattern))
    if len(found) != 1:
        sys.exit(f'kit gate: {len(found)} {pattern} in {kit}')
    return found[0]


def find_tool(name, relative):
    """NAME beside the kit-gate copy (KIT/scripts) or in the tree's RELATIVE folder above it."""
    for base in (HERE, *HERE.parents):
        for candidate in (base / name, base / relative / name):
            if candidate.is_file():
                return candidate
    sys.exit(f'kit gate: no {name} found')


def identity_checker():
    """check-unit-identity.py beside the kit-gate copy (KIT/scripts) or up to the tree's tooling/identity."""
    return find_tool('check-unit-identity.py', 'tooling/identity')


def unit_identity(kit):
    """(forward ADT, verdicts, missing required verdicts) of the kit's composed forward kernel.macho.adt."""
    adt = one(kit, 'inst-*/esp/*/*/kernel.macho.adt')      # derive-step36p16-installers.py moves the composed volume there
    done = subprocess.run([sys.executable, '-I', identity_checker(), adt], capture_output=True, text=True)
    verdicts = dict(line.split('=', 1) for line in done.stdout.splitlines() if '=' in line)
    missing = [name for name in IDENTITY_VERDICTS if verdicts.get(name) != 'PASS']
    return adt, verdicts, missing


def main():
    kit = Path(sys.argv[1]).resolve()
    adt, verdicts, missing = unit_identity(kit)
    details = ' '.join(f'{name}={verdicts.get(name, "MISSING")}' for name in IDENTITY_VERDICTS)
    print(f'kit gate: unit identity {details}')
    if missing:
        print('kit gate: the forward ADT is not a per-unit identity: refusing a shared-identity kit')
        return 3
    kc, trust = one(kit, 'KC-*.bin'), one(kit, 'K-*.macho.trustcache')
    bundle, live = one(kit, 'metal/*.bundle'), one(kit, 'ul-*/live/live.json')
    machos = [bundle / 'Contents/MacOS' / n for n in ('NativeAdrenoMetal', 'libpiano_a830_direct.dylib',
                                                      'libpiano_a830_compiler.dylib')]
    rows = {row['dest']: row for row in json.loads(live.read_text())['files']}
    staged = []
    for macho in machos:
        dest = f'/private/var/ngpu/app-library/Frameworks/{macho.relative_to(bundle.parent)}'
        if dest not in rows:
            sys.exit(f'kit gate: the userland does not install {dest}')
        staged.append(live.parent / 'staging' / rows[dest]['staged'])
        if not sha256(macho) == rows[dest]['sha256'] == sha256(staged[-1]):
            sys.exit(f'kit gate: the userland installs another {macho.name} than {bundle.name} holds')
    if sys.argv[2:] == ['--sealed']:
        sums = dict(reversed(line.split('  ', 1)) for line in (kit / 'SHA256SUMS').read_text().splitlines())
        for path in (kc, trust, live, adt, *machos, *staged, *sorted((kit / 'scripts').glob('*.*'))):
            if sums.get(path.relative_to(kit).as_posix()) != sha256(path):
                sys.exit(f'kit gate: {path.relative_to(kit)} is not the sealed file')
    done = subprocess.run([sys.executable, '-I', find_tool('check-gpu-abi-match.py', 'tooling/k27'),
                           '--kc', kc, '--nam', bundle, '--trust-cache', trust],
                          capture_output=True, text=True)
    print((done.stdout + done.stderr).strip())
    if done.returncode:
        print('kit gate: the collection and the GPU userland do not match: nothing may be installed')
        return 3
    print(f'kit gate: PASS {kc.name} and {bundle.name}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
