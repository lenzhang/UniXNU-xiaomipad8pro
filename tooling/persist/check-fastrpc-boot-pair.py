#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify the FastRPC DMA and held-list ADT opt-ins against a bundled DarwinBoot FD."""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--adt', type=Path, required=True)
    parser.add_argument('--fd', type=Path, required=True)
    parser.add_argument('--boot-image', type=Path,
                        help='also verify that this image contains the same firmware volume')
    args = parser.parse_args()
    maint = common.by_path('maint_session', Path(__file__).with_name('maint-session.py'))
    memory, _ = maint.plan_tools()
    try:
        adt = args.adt.read_bytes()
        if memory.ensure_memory_plan_placeholders(adt) != adt:
            raise ValueError('ADT has no universal memory-plan placeholders')
        optional = memory.optional_properties(adt)
        required = {'piano-fastrpc-dma', 'darwinboot-memory-held'}
        if missing := required - optional.keys():
            raise ValueError(f'ADT lacks {", ".join(sorted(missing))}')
        fd = args.fd.read_bytes()
        names = maint.fd_plan_names(fd)
        if names is None:
            raise ValueError('FD firmware volume is unreadable')
        if args.boot_image and fd not in args.boot_image.read_bytes():
            raise ValueError('boot image does not contain the specified FD')
        if missing := maint.adt_plan_names(adt) - names:
            raise ValueError(f'DarwinBoot cannot write {", ".join(sorted(missing))}')
    except (OSError, ValueError) as error:
        parser.exit(1, f'FastRPC boot pair: {error}\n')
    print('PASS: DarwinBoot writes the ADT memory plan, FastRPC low DMA and held list')


if __name__ == '__main__':
    main()
