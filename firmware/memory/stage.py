#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the Piano SEC memory library in the prepared board source tree."""
from pathlib import Path
import re
import shutil
import sys

SOURCE = Path(__file__).resolve().parent


def stage(board):
    library = board / 'Library/MemoryMapLib'
    memory = library / 'MemoryMapLib.c'
    source = memory.read_text()
    if '#include "PianoMemoryMap.inc"' not in source:
        # Keep every board row, including MMIO and the executable FD attributes.
        # Replace the accessor, which otherwise always returns the static array.
        table = re.search(r'\bgMemoryDescriptor\s*\[\s*\]\s*=\s*\{.*?\n\s*\};', source, re.S)
        if not table or not re.search(r'\bGetMemoryMap\s*\(', source[table.end():]):
            raise ValueError(f'Cannot locate pianoPkg descriptor table in {memory}')
        source = source[:table.end()].replace('gMemoryDescriptor', 'mBaseMemoryDescriptor')
        source += '\n#include "PianoMemoryMap.inc"\n'
    for name in ('PianoMemoryFdt.h', 'PianoMemoryFdt.c', 'PianoMemoryMap.inc', 'PianoBoard.h'):
        shutil.copyfile(SOURCE / name, library / name)
    inf = library / 'MemoryMapLib.inf'
    text = inf.read_text()
    if 'PianoMemoryFdt.c' not in text:
        if 'MemoryMapLib.c' not in text:
            raise ValueError(f'Missing MemoryMapLib source in {inf}')
        inf.write_text(text.replace('MemoryMapLib.c', 'MemoryMapLib.c\n  PianoMemoryFdt.c', 1))
    # RamManagerDxe promotes holes in the descriptor map to conventional RAM
    # from SMEM. SEC already supplied every granted high run and eligible low page.
    for path in [board / 'piano.fdf', *(board / 'Include').glob('*.inc')]:
        text = path.read_text()
        staged = re.sub(r'(?im)^[ \t]*INF\s+[^\n]*?/RamManagerDxe\.inf\b[^\n]*\n', '', text)
        if staged != text:
            path.write_text(staged)
    memory.write_text(source)


if __name__ == '__main__':
    stage(Path(sys.argv[1]))
