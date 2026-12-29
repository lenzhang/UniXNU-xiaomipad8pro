#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""kit-gate.py KIT [--sealed]: the kit's kernel collection and its GPU userland belong together (host only).

A collection refuses a GPU plugin of another submit ABI, and the pad then has no login window. So: the plugin the userland layer
installs is the one in KIT/metal, and the binaries of the two sides name the same ABI. --sealed: the files read here are the sealed
ones. The installer runs the kit's own copy before its first tablet command. Exit 3: they do not match."""
import hashlib
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def sha256(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def one(kit, pattern):
    found = list(kit.glob(pattern))
    if len(found) != 1:
        sys.exit(f'kit gate: {len(found)} {pattern} in {kit}')
    return found[0]


def main():
    kit = Path(sys.argv[1]).resolve()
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
        for path in (kc, trust, live, *machos, *staged, *sorted((kit / 'scripts').glob('*.*'))):
            if sums.get(path.relative_to(kit).as_posix()) != sha256(path):
                sys.exit(f'kit gate: {path.relative_to(kit)} is not the sealed file')
    done = subprocess.run([sys.executable, '-I', HERE / 'check-gpu-abi-match.py', '--kc', kc, '--nam', bundle, '--trust-cache', trust],
                          capture_output=True, text=True)
    print((done.stdout + done.stderr).strip())
    if done.returncode:
        print('kit gate: the collection and the GPU userland do not match: nothing may be installed')
        return 3
    print(f'kit gate: PASS {kc.name} and {bundle.name}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
