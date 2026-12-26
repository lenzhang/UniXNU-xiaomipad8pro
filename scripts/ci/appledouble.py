#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read the -dM preprocessor dump for the finished k273 VFS build recipe.

Exit 0 for enabled, 1 for absent/disabled, 2 for inconclusive input. Feed the
actual translation unit's complete effective macros, never MASTER or a patch.
"""
import argparse
from pathlib import Path
import re
import sys


def state(dump):
    macros = re.findall(r'^#define[ \t]+(CONFIG_\w+)\b([^\n]*)', dump, re.M)
    if not macros:
        raise ValueError('no kernel configuration macros')
    values = {value.strip() for name, value in macros if name == 'CONFIG_APPLEDOUBLE'}
    if not values:
        return 'absent'
    if values == {'1'}:
        return 'on'
    if values == {'0'}:
        return 'off'
    raise ValueError('ambiguous CONFIG_APPLEDOUBLE')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dump', type=Path)
    args = parser.parse_args()
    try:
        result = state(args.dump.read_text())
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print('CONFIG_APPLEDOUBLE', result)
    return int(result != 'on')


if __name__ == '__main__':
    sys.exit(main())
