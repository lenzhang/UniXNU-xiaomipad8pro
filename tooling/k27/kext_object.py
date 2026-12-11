# SPDX-License-Identifier: GPL-2.0-or-later
"""Read native kext function boundaries and relocations from a Mach-O object."""

from bisect import bisect_right
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kc'))
from kc_native import Object


class TextObject:
    def __init__(self, path):
        obj = Object(path, const_to_text=False)
        index, self.section = next((index, section)
                                   for index, section in enumerate(obj.sections, 1)
                                   if (section.segment, section.name) == ('__TEXT', '__text'))
        self.functions = {symbol.name: symbol.value for symbol in obj.symbols
                          if symbol.section == index and symbol.type & 0xee == 0x0e
                          and not symbol.name.startswith('ltmp')}
        self.boundaries = sorted({*self.functions.values(), self.section.address + self.section.size})
        self.relocations = [(self.section.address + offset, flags >> 28, obj.symbols[flags & 0xffffff].name)
                            for offset, flags in self.section.relocations if flags & (1 << 27) and flags >> 28 != 10]

    def code(self, start):
        end = self.boundaries[bisect_right(self.boundaries, start)]
        base = self.section.address
        return self.section.data[start - base:end - base]
