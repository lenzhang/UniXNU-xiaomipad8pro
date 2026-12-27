# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""A synthetic stock collection with the row 34 kexts, linked through the owned layout and builder. No Apple bytes."""

import importlib.util
import os
from pathlib import Path
import plistlib
import shutil
from struct import pack, pack_into
import subprocess
import sys

TESTS = Path(__file__).resolve().parents[1]
TOOLS = TESTS.parent
sys.path[:0] = [str(Path(__file__).resolve().parent), str(TOOLS)]

spec = importlib.util.spec_from_file_location('owned_kc', TESTS / 'test-owned-kc.py')
owned = importlib.util.module_from_spec(spec)
spec.loader.exec_module(owned)

from kc_layout import BASE, PAGE
from row34_inventory import SEVEN

KERNEL, STOCK, IMPORT = owned.KERNEL, owned.STOCK, owned.IMPORT
DROPPED = 'com.fixture.dropped'     # no root and no library: its code makes room for what moves
HID, KPI, PPP = 'com.apple.iokit.IOHIDFamily', 'com.apple.kpi.bsd', 'com.apple.nke.ppp'
CONTROLLER, PERSONALITY, CD9660, UDF, WEBDAV, L2TP, PPPOE = SEVEN
# OSBundleLibraries between executables in the 27.3 mac17j collection (26C5035r). Every kext also names the KPIs.
LIBRARIES = {HID: (), CONTROLLER: (HID,), PERSONALITY: (HID,), CD9660: (), UDF: (), WEBDAV: (),
             PPP: (), L2TP: (PPP,), PPPOE: (PPP,)}
# As in mac17j, udf and webdav are the last two __TEXT_EXEC of the collection, below __KLD and under the replacement kernel's
# text, unaligned in their pages, and one that was kept before (corecrypto there, IOHIDFamily here) lies above the others.
EXEC = {name: 0x80000 + i * 0x1000 for i, name in enumerate(LIBRARIES)} | {HID: 0xc8000, UDF: 0xe0230, WEBDAV: 0xe1030}
CODE_SIZE = dict.fromkeys(LIBRARIES, 0x1000) | {UDF: 0xdf4, WEBDAV: 0xf08}
EXEC[DROPPED], CODE_SIZE[DROPPED] = 0x84000, 0x2000
ORDER = [*LIBRARIES, DROPPED]
SIZE = 0x1000
CONST, DATA = 0x58000, 0x260000
START, HELPER = 0x10, 0x40          # a kext's two functions, in its __text
RET, NOP = 0xd65f03c0, 0xd503201f
FUNCTIONS = 0x180                   # LC_FUNCTION_STARTS after the kext's symbols, in the fixture's __LINKEDIT


def slot(name, start):
    return start + ORDER.index(name) * SIZE


def adrp(pc, page):
    offset = (page - (pc & ~0xfff)) >> 12
    return 0x90000000 | (offset & 3) << 29 | (offset >> 2 & 0x7ffff) << 5


def uleb(values):
    out = bytearray()
    for value in values:
        while value >> 7:
            out.append(value & 0x7f | 0x80)
            value >>= 7
        out.append(value)
    return bytes(out)


def code(name, at, size):
    """A kext's instructions as the collection has them: ADRP and ADD to its own data and code, branches inside its code."""
    words = [NOP] * (size // 4)
    start, helper = START // 4, HELPER // 4
    pc = STOCK + at + START
    own = STOCK + slot(name, CONST) + 0x100
    words[start:start + 6] = [adrp(pc, own & ~0xfff), 0x91000000 | (own & 0xfff) << 10,         # its __DATA_CONST
                              adrp(pc + 8, (STOCK + at + HELPER) & ~0xfff), 0x91000000 | ((at + HELPER) & 0xfff) << 10,
                              0x94000000 | (helper - start - 4), RET]                           # bl helper
    words[helper:helper + 3] = [0xb4000040, 0x17ffffff, RET]                                    # cbz +8, b -4, ret
    words[-1] = RET
    return pack(f'<{len(words)}I', *words)


def stock(leave_out=(), listed_twice=(), subtype=2, exec_at=(), code_size=(), poke=()):
    """The base. exec_at and code_size place code elsewhere, poke writes instruction words at offsets."""
    places, sizes = EXEC | dict(exec_at), CODE_SIZE | dict(code_size)
    data = bytearray(0x290000)
    kernel = {'__TEXT': 0x8000, '__DATA_CONST': 0x40000, '__LASTDATA_CONST': 0x54000, '__TEXT_EXEC': 0xd0000,
              '__KLD': 0xf4000, '__LAST': 0xf8000, '__KLDDATA': 0x230000, '__DATA': 0x234000, '__BOOTDATA': 0x244000,
              '__LINKINFO': 0x280000}
    commands = [owned.segment(STOCK + at, name, PAGE, offset=at) for name, at in kernel.items()]
    commands.append(owned.segment(STOCK + 0x284000, '__LINKEDIT', 3 * PAGE, offset=0x284000))
    commands.append(owned.symbols(data, 0x284000, [(IMPORT, 0xf, 1, STOCK + 0xd0000)]))
    owned.put(data, 0x8000, owned.header(2, commands))

    rows = [{'CFBundleIdentifier': KPI, 'OSKernelResource': True}]
    pointers = {}
    names = [name for name in ORDER if name not in leave_out]
    for name in names:
        text, const, values = slot(name, 0x1c000), slot(name, CONST), slot(name, DATA)
        at, size = places[name], sizes[name]
        linkedit = 0x285000 + ORDER.index(name) * 0x200
        libraries = LIBRARIES.get(name, ())
        table = owned.symbols(data, linkedit, [
            (f'_{name.rsplit(".", 1)[1]}_start', 0xf, 1, STOCK + at + START), ('_helper', 0xe, 1, STOCK + at + HELPER),
            ('_const', 0xe, 2, STOCK + const + 0x100), ('_absent', 1, 0, 0)])
        functions = uleb([at + START - text, HELPER - START]) + bytes(3)
        owned.put(data, linkedit + FUNCTIONS, functions)
        head = bytearray(owned.header(11, [
            owned.segment(STOCK + text, '__TEXT', SIZE, offset=text),
            owned.segment(STOCK + at, '__TEXT_EXEC', size, [('__text', STOCK + at, size, at)], at),
            owned.segment(STOCK + const, '__DATA_CONST', SIZE, offset=const),
            owned.segment(STOCK + values, '__DATA', SIZE, offset=values),
            owned.segment(STOCK + 0x284000, '__LINKEDIT', 3 * PAGE, offset=0x284000),
            table, pack('<4I', 0x26, 16, linkedit + FUNCTIONS, len(functions))]))
        pack_into('<I', head, 8, subtype)
        owned.put(data, text, head)
        pack_into('<Q', data, values + 156, STOCK + text)
        owned.put(data, at, code(name, at, size))
        for i, target in enumerate([0xd0000, *(places[library] for library in libraries),
                                    at + START, at + HELPER | 0x8001c0de << 32]):     # own functions, the last one signed
            pointers[const + 8 * i] = target
        row = {'CFBundleIdentifier': name, 'CFBundleVersion': '1.0', '_PrelinkExecutableLoadAddr': STOCK + text - (1 << 64),
               '_PrelinkKmodInfo': STOCK + values - (1 << 64),
               'OSBundleLibraries': dict.fromkeys((KPI, *libraries), '1.0')}
        rows += [row] * (2 if name in listed_twice else 1)
    for offset, word in dict(poke).items():
        pack_into('<I', data, offset, word)

    info = plistlib.dumps({'_PrelinkInfoDictionary': rows})
    owned.put(data, 0x100000, info)
    starts = [0xffff] * 12
    sites = sorted(pointers)
    for i, site in enumerate(sites):
        page = (site - 0x40000) // PAGE
        starts[page] = min(starts[page], (site - 0x40000) % PAGE)
        follows = i + 1 < len(sites) and (sites[i + 1] - 0x40000) // PAGE == page
        pack_into('<Q', data, site, pointers[site] | ((sites[i + 1] - site) // 4 if follows else 0) << 51)
    fixups = pack('<7I', 0, 28, 0, 0, 0, 1, 0) + pack('<II', 1, 8)
    fixups += pack('<IHHQIH', 46, PAGE, 8, 0x40000, 0, len(starts)) + pack('<12H', *starts)
    owned.put(data, 0x284400, fixups)
    top = [owned.segment(STOCK + low, name, high - low, sections, low) for name, low, high, sections in (
        ('__TEXT', 0, PAGE, ()), ('__PRELINK_TEXT', PAGE, 0x40000, ()), ('__DATA_CONST', 0x40000, 0x70000, ()),
        ('__TEXT_EXEC', 0x74000, 0xfc000, ()), ('__TEXT_BOOT_EXEC', 0xfc000, 0x100000, ()),
        ('__PRELINK_INFO', 0x100000, 0x220000, [('__info', STOCK + 0x100000, len(info), 0x100000)]),
        ('__DATA', 0x220000, 0x280000, ()), ('__LINKEDIT', 0x280000, 0x290000, ()))]
    top += [owned.entry(KERNEL, 0x8000), *(owned.entry(name, slot(name, 0x1c000)) for name in names),
            pack('<4I', 0x80000034, 16, 0x284400, len(fixups))]
    owned.put(data, 0, owned.header(12, top))
    return bytes(data)


def tools_with_keep(directory, keep):
    """The collection tools beside another keep list (kc_layout.py reads the one next to it)."""
    target = Path(directory) / 'kc'
    shutil.copytree(TOOLS, target, ignore=shutil.ignore_patterns('__pycache__', '*.json'))
    (target / 'kc-keep.txt').write_text('\n'.join(keep) + '\n')
    return target


def run(tool, *args):
    env = {name: value for name, value in os.environ.items() if not name.startswith(('KC_', 'PIANO_'))}
    return subprocess.run([sys.executable, tool, *args], capture_output=True, text=True, env=env, timeout=30)
