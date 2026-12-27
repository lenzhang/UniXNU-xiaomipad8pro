#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""List the row 34 Apple extensions of a base or linked collection: identity, architecture, libraries and load order.

    row34_inventory.py KC.bin [--ids ID ...]

Reads load commands and the prelink property list only. Exit 1 when an ID or one of its libraries is absent, listed
twice, has no executable, or is not an arm64e kext bundle.
"""

import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from fileset_kc import Kernelcache, MACH_HEADER
from kc_layout import prelink_info

SEVEN = (
    'com.apple.iokit.IOGameControllerFamily', 'com.apple.driver.AppleGameControllerPersonality',
    'com.apple.filesystems.cd9660', 'com.apple.filesystems.udf', 'com.apple.filesystems.webdav',
    'com.apple.nke.l2tp', 'com.apple.nke.pppoe',
)
ARM64E_KEXT = (0xfeedfacf, 0x0100000c, 2, 11)


def load_order(rows, roots):
    """The libraries of the roots before the kexts that link them, each once."""
    libraries = {row['CFBundleIdentifier']: sorted(row.get('OSBundleLibraries', {})) for row in rows}
    order, state = [], {}

    def visit(identifier):
        if state.get(identifier) == 'open':
            raise ValueError(f'{identifier}: dependency cycle')
        if identifier in state:
            return
        state[identifier] = 'open'
        for library in libraries.get(identifier, ()):
            visit(library)
        state[identifier] = 'done'
        order.append(identifier)

    for root in roots:
        visit(root)
    return order


def problems(kc, rows, roots):
    """Everything that keeps one of the roots from loading, by the ID it belongs to."""
    named = [row['CFBundleIdentifier'] for row in rows]
    resources = {row['CFBundleIdentifier'] for row in rows if row.get('OSKernelResource')}
    found = []
    for identifier in load_order(rows, roots):
        count = named.count(identifier)
        if count != 1:
            found.append(f'{identifier}: ' + ('absent from the prelink list' if not count else f'listed {count} times'))
        if identifier in resources or not count:
            continue
        if identifier not in kc.entries:
            found.append(f'{identifier}: no executable in the collection')
            continue
        magic, cpu, subtype, kind, *_ = MACH_HEADER.unpack_from(kc.data, kc.entries[identifier]['fileoff'])
        if (magic, cpu, subtype & 0xffffff, kind) != ARM64E_KEXT:
            found.append(f'{identifier}: not an arm64e kext bundle (cpu {cpu:#x}/{subtype:#x}, type {kind})')
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('kc', type=Path)
    parser.add_argument('--ids', nargs='+', default=SEVEN)
    args = parser.parse_args()
    kc = Kernelcache(args.kc.read_bytes())
    rows = prelink_info(kc)['_PrelinkInfoDictionary']
    versions = {row['CFBundleIdentifier']: row.get('CFBundleVersion', '?') for row in rows}
    wrong = problems(kc, rows, args.ids)
    for identifier in args.ids:
        bad = [line for line in wrong if line.startswith(f'{identifier}:')]
        print(f'{identifier} {versions.get(identifier, "-")}: {"OPEN" if bad else "present"}')
    print('load order: ' + ' '.join(name for name in load_order(rows, args.ids) if name in kc.entries))
    for line in wrong:
        print(f'problem: {line}')
    return bool(wrong)


if __name__ == '__main__':
    sys.exit(main())
