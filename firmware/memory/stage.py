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
        # Preserve the board accessor signature and any unrelated helpers.
        table = re.search(r'\bgMemoryDescriptor\s*\[\s*\]\s*=\s*\{.*?\n\s*\};', source, re.S)
        if not table:
            raise ValueError(f'Cannot locate pianoPkg descriptor table in {memory}')
        tail = source[table.end():]
        tail, rows = re.subn(r'=\s*gMemoryDescriptor\s*;',
                             '= mRegionCount ? gMemoryDescriptor : mBaseMemoryDescriptor;', tail)
        tail, count = re.subn(r'ARRAY_SIZE\s*\(\s*gMemoryDescriptor\s*\)',
                              '(mRegionCount ? mRegionCount : (UINT8)ARRAY_SIZE (mBaseMemoryDescriptor))', tail)
        if not rows or not count:
            raise ValueError(f'Cannot locate pianoPkg descriptor accessor in {memory}')
        source = source[:table.end()].replace('gMemoryDescriptor', 'mBaseMemoryDescriptor')
        source += '\n#include "PianoMemoryMap.inc"\n' + tail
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
    for path in [*board.glob('*.fdf'), *(board / 'Include').glob('*.inc')]:
        text = path.read_text()
        staged = re.sub(r'(?im)^[ \t]*INF\s+[^\n]*?/RamManagerDxe\.inf\b[^\n]*\n', '', text)
        if staged != text:
            path.write_text(staged)
    memory.write_text(source)


def stage_sec(module):
    """The SEC caller directly consumes pianoPkg's MemoryMapLib."""
    inf = module / 'Sec.inf'
    text = inf.read_bytes()
    if re.search(rb'(?m)^[ \t]*MemoryMapLib\b', text):
        return
    header = re.search(rb'(?im)^\[LibraryClasses\][ \t]*(\r?\n)', text)
    if not header:
        raise ValueError(f'Missing SEC library class section in {inf}')
    inf.write_bytes(text[:header.end()] + b'  MemoryMapLib' + header[1] + text[header.end():])


def stage_loader(driver):
    """Install after DarwinBoot's numbered patches in the fresh private copy."""
    source = driver / 'DarwinBoot.c'
    text = source.read_text()
    # The bodies come from the external DarwinBoot pin. Remove only the old
    # run finder and its caller, keeping the intervening diagnostics.
    if '#include "PianoMemoryAdt.inc"' not in text:
        raise ValueError('Missing DarwinBoot live handoff patch')
    for name in ('AllocateWindowLegacy', 'RunEnd'):
        pattern = rf'(?ms)^STATIC[ \t\n]+[A-Z0-9_]+[ \t\n]+{name} *\(.*?^\}}\n'
        text, count = re.subn(pattern, '', text)
        if count != 1:
            raise ValueError(f'Expected the superseded {name} in {source}')
    source.write_text(text)
    for name in ('PianoMemoryFdt.h', 'PianoMemoryFdt.c', 'PianoBoard.h', 'PianoMemoryAdt.inc', 'MemoryPlan.h', 'PianoScmExit.h',
                 'PianoDdrHold.h'):
        shutil.copyfile(SOURCE / name, driver / name)


if __name__ == '__main__':
    {'board': stage, 'sec': stage_sec, 'loader': stage_loader}[sys.argv[1]](Path(sys.argv[2]))
