#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Does a linked kernel, or one bundle of a kernel collection, define these symbols? The build scripts' probe (tooling/k27/probe.sh).

    probe-symbols.py KERNEL SYMBOL...                    each is defined in the kernel (a Mach-O or a collection holding it)
    probe-symbols.py --bundle ID COLLECTION SYMBOL...    each has exactly one external definition in that bundle

Prints "present" or "absent" and exits 0. A file that cannot be read or parsed, a bundle the collection does not have and an empty
symbol table are errors (non-zero exit, no answer): none of them says anything about the symbols.
"""
import argparse
import runpy
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def kernel_definitions(path):
    macho = runpy.run_path(str(REPO / 'tooling/k27/check-kext-imports.py'))
    rows = list(macho['symbols'](path.read_bytes()))
    return len(rows), [name for name, kind, *_ in rows
                       if not kind & macho['N_STAB'] and kind & macho['N_TYPE'] == macho['N_SECT']]


def bundle_definitions(path, bundle):
    sys.path.insert(0, str(REPO / 'tooling/kc'))
    from fileset_kc import Kernelcache
    collection = Kernelcache(path.read_bytes())
    if bundle not in collection.entries:
        raise ValueError(f'{path}: no {bundle} in this collection')
    rows = collection.symbols(collection.macho(bundle))
    return len(rows), [name for name, kind, _, _, value in rows if kind & 0xef == 0x0f and value]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--bundle')
    parser.add_argument('file', type=Path)
    parser.add_argument('symbols', nargs='+')
    args = parser.parse_args()
    count, defined = bundle_definitions(args.file, args.bundle) if args.bundle else kernel_definitions(args.file)
    if not count:
        raise ValueError(f'{args.file}: no symbol table{" in " + args.bundle if args.bundle else ""}')
    found = [defined.count(name) for name in args.symbols]
    print('present' if all(n == 1 if args.bundle else n for n in found) else 'absent')


if __name__ == '__main__':
    main()
