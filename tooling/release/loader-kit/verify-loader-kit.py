#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline gate of a composed kit that ships the loader: read-only, no device, no key.

  verify-loader-kit.py KIT_DIR [--pad PAD ...] [--avbtool avbtool.py] [--key PAD=PUBLIC.pem ...] [--repo DIR]

KIT_DIR is a sealed or composed out/stepNN-padX (inst-sNN/pins.json, esp-sNN-padX/). Per unit it proves what the owner's
2026-12-19 rule asks of the package step (BOOT-FINAL.md defects 1-3): the kit's boot_a IS the signed loader (forward and
recovery pair), signed with the unit's own key; the kit's firmware volume is the loader's (no debug text on the panel, both
logo readers) and is the one inside that boot_a; EFI/UniXNU/boot-logo.bin is on the forward ESP and is the logo the pins name;
the launcher binds that logo and that firmware volume. Prints PASS/FAIL lines; exit 1 on any FAIL.
"""
import argparse
import hashlib
import json
import re
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'tooling/persist'))
LOGO_PATH = 'EFI/UniXNU/boot-logo.bin'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def pblg(data):
    """True for the file generate-boot-logo.js writes: PBLG v1, A8, at most 1024x1024, CRC of the bitmap."""
    if len(data) < 32:
        return False
    magic, version, width, height, fmt, stride, length, crc = struct.unpack_from('<4s7I', data)
    return (magic == b'PBLG' and version == 1 and fmt == 1 and 0 < width <= 1024 and 0 < height <= 1024
            and stride == width and length == width * height == len(data) - 32 and crc == zlib.crc32(data[32:]))


def verify(kit, pads, avbtool, repo, keys=None, launcher_checks=True):
    """[(ok, message)] for every unit of KIT named in PADS (all the kit's when empty)."""
    results, keys = [], keys or {}

    def check(ok, message):
        results.append((bool(ok), message))
        return ok

    import common  # tooling/persist/common.py
    inst = next(iter(sorted(kit.glob('inst-s36p*'))), None)
    if inst is None or not (inst / 'pins.json').is_file():
        return [(False, f'{kit}: no inst-s36pNN/pins.json (not a composed kit)')]
    pins = json.loads((inst / 'pins.json').read_text())
    release = inst.name.removeprefix('inst-')
    units = sorted(pins['pads'])
    for pad in pads or units:
        if not check(pad in units, f'{pad}: a unit of this kit ({", ".join(units)})'):
            continue
        entry = pins['pads'][pad]
        signed = entry.get('selector_v2', {}).get('signed') or {}
        # compose clones the signed candidate into the kit (verified from the kit's copy, never the source folder)
        image = next(iter(sorted(inst.rglob(signed.get('image', 'missing')))), Path(entry.get('selector_v2', {}).get('source', '/nonexistent')) / signed.get('image', 'missing'))
        check(image.is_file() and digest(image) == signed.get('sha256'),
              f'{pad}: the kit holds the boot_a {signed.get("image")} ({str(signed.get("sha256"))[:8]}) it pins')
        recovery = entry.get('rollback_boot', {})
        check(recovery.get('boot_a') == signed.get('image') and recovery.get('sha256') == signed.get('sha256'),
              f'{pad}: the recovery pair keeps this loader over the predecessor\'s ESP (the loader is the unit\'s boot_a both ways)')
        previous = entry.get('selector_v2', {}).get('previous') or {}
        # The loader step records the boot_a the unit ran before it as the deeper rollback. A later package step over an installed
        # loader step keeps that loader as boot_a: there the boot_a it ran before IS the loader (boot_a unchanged both ways).
        same = previous.get('sha256') == signed.get('sha256')
        check(bool(previous.get('sha256')),
              f'{pad}: the boot_a the unit ran before ({str(previous.get("sha256"))[:8]}) is recorded'
              + (' and is this loader (boot_a unchanged by this step)' if same else ' as the deeper rollback and differs from the loader'))
        # The unit's own public key: compose pins the name and SHA-256 of the --selector-key it verified with (the file is not
        # cloned into the kit), so --key PAD=PEM supplies it here, checked against the pin; no pin: the kit's own key.
        pinned = entry.get('selector_v2', {}).get('key')
        key = keys.get(pad) if pinned else inst / 'boot/boot-signing.pub.pem'
        if pinned and key is not None:
            check(key.is_file() and digest(key) == pinned.get('sha256'), f'{pad}: --key {key.name} is the public key the pins name ({pinned.get("image")} {str(pinned.get("sha256"))[:8]})')
        if avbtool is not None and image.is_file() and key is not None and key.is_file():
            with tempfile.TemporaryDirectory(prefix='verify-avb.') as scratch:
                # avbtool resolves the hash descriptor's partition "boot" beside the image: a link named boot.img (as compose does)
                (Path(scratch) / 'boot.img').symlink_to(image.resolve())
                verified = subprocess.run([sys.executable, '-I', str(avbtool), 'verify_image', '--image', str(Path(scratch) / 'boot.img'),
                                           '--key', str(key)], capture_output=True, text=True)
            check(verified.returncode == 0, f'{pad}: avbtool verifies the loader with {key.name} (the unit\'s own public key)')
        elif avbtool is not None and pinned:
            check(False, f'{pad}: the pins name the unit\'s key {pinned.get("image")}: pass --key {pad}=THAT.pem to verify the signature')
        fd = inst / 'fd' / f'fd-{release}.fd'
        check(fd.is_file() and digest(fd) == pins.get('fd_sha256'), f'{pad}: kit fd-{release}.fd is the FD the pins name ({str(pins.get("fd_sha256"))[:8]})')
        if fd.is_file():
            loader_fd = subprocess.run([sys.executable, '-I', str(repo / 'tooling/switch/check-fd-patch.py'), '--fd', str(fd), '--require-loader'],
                                       capture_output=True, text=True)
            check(loader_fd.returncode == 0, f'{pad}: check-fd-patch --require-loader on the kit FD (no debug text on the panel, both logo readers)'
                  + ('' if loader_fd.returncode == 0 else ': ' + '; '.join(l for l in loader_fd.stdout.splitlines() if l.startswith('FAIL'))[:400]))
        esp_dir = kit / f'esp-{release}-{pad}'
        adt, esp = esp_dir / 'kernel.macho.adt', esp_dir / 'esp.img'
        if fd.is_file() and image.is_file() and adt.is_file():
            pair = subprocess.run([sys.executable, '-I', str(repo / 'tooling/persist/check-fastrpc-boot-pair.py'), '--adt', str(adt), '--fd', str(fd),
                                   '--boot-image', str(image)], capture_output=True, text=True)
            check(pair.returncode == 0, f'{pad}: the FD pair (ADT memory plan, kit FD, firmware volume inside the loader)'
                  + ('' if pair.returncode == 0 else ': ' + (pair.stdout + pair.stderr).strip().splitlines()[-1][:300]))
        logo = entry.get('boot_logo') or {}
        check(bool(logo.get('sha256')), f'{pad}: the pins name the unit\'s boot logo ({str(logo.get("sha256"))[:8]}, {logo.get("width")}x{logo.get("height")})')
        if esp.is_file():
            files = common.fat32_read(esp, expected_sha=digest(esp))['files']
            data = next((value for path, value in files.items() if path.casefold() == LOGO_PATH.casefold()), None)
            check(data is not None and pblg(data) and sha(data) == logo.get('sha256'),
                  f'{pad}: the forward ESP carries {LOGO_PATH}, a valid PBLG file, the logo the pins name (nothing turns it off)')
        else:
            check(False, f'{pad}: no forward ESP image at {esp}')
        if launcher_checks:
            launcher = next(iter(sorted(inst.glob('install-s36p*.sh'))), None)
            text = launcher.read_text() if launcher else ''
            check(logo.get('sha256') and logo['sha256'] in text, f'{pad}: the launcher binds the boot logo ({str(logo.get("sha256"))[:8]})')
            check(pins.get('fd_sha256') and pins['fd_sha256'] in text, f'{pad}: the launcher binds the kit firmware volume ({str(pins.get("fd_sha256"))[:8]})')
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('kit', type=Path)
    parser.add_argument('--pad', action='append', default=[])
    parser.add_argument('--avbtool', type=Path, help='avbtool.py: verify each loader with its public key')
    parser.add_argument('--key', action='append', default=[], metavar='PAD=PUBLIC.pem', help='the unit\'s boot public key (what compose got as --selector-key)')
    parser.add_argument('--no-launcher', action='store_true', help='the kit has no derived launcher yet: skip the two launcher checks')
    parser.add_argument('--repo', type=Path, default=REPO)
    args = parser.parse_args()
    keys = {item.partition('=')[0]: Path(item.partition('=')[2]).resolve() for item in args.key}
    results = verify(args.kit.resolve(), args.pad, args.avbtool, args.repo, keys, not args.no_launcher)
    for ok, message in results:
        print(('PASS ' if ok else 'FAIL ') + message)
    failed = sum(not ok for ok, _ in results)
    print(f'{"FAIL" if failed else "PASS"}: loader kit checks, {failed} failures')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
