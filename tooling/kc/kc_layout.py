#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Plan a native kernel relink into an Apple KC, or check a linked kernel's addresses."""

import argparse
import hashlib
import json
import plistlib
import sys
from pathlib import Path
from struct import error as StructError
from tempfile import TemporaryDirectory

from fileset_kc import Kernelcache, load_commands, segment_at
import kc_move

HERE = Path(__file__).resolve().parent
PAGE = 0x4000
# Where tooling/kernel/native-make.sh links the kernel (ARM64_LINK_ADDR, k27 0142): the collection's mach header, the
# kernel's __TEXT one page above it. VM_MIN_KERNEL_ADDRESS + 16 MiB + 0x4000, the same offset inside its 2 MiB block
# as the -64 GiB link before it (LEGACY_LINK_BASE). Only the planner (--write) uses it as such; a linked kernel's base
# is read from the kernel (kernel_base), and kc-build.py links the collection at the base of the kernel it is given.
LINK_BASE = 0xffffffe001004000
LEGACY_LINK_BASE = 0xfffffff007004000
# The collection base of the current run: LINK_BASE until use_kernel_base() reads a kernel's.
BASE = LINK_BASE
GROWTH = 0x10000
# The kernel's __DATA gets twice that (2026-12-23, W-084): with 0x10000 it had about 11-16 KB left after k27 0175, and an
# overflow is a link failure. Only the data parts below __BOOTDATA move down; the other segments keep their places.
# __TEXT_EXEC as well since nfs is kept (2026-12-27): its code ends 0xf10c below the estimate of the 0065 reference. With
# 0x10000 it stayed and the kernel's text started above it, 0xad8000 of room instead of 0xba0000. Now it moves too.
GROWTH_BY_SEGMENT = {'__DATA': 0x20000, '__TEXT_EXEC': 0x20000}
GROWABLE = ('__TEXT', '__TEXT_EXEC', '__DATA_CONST', '__DATA', '__BOOTDATA')
DATA_PARTS = ('__KLDDATA', '__DATA', '__BOOTDATA')
MARKERS = ('__PRELINK_DATA', '__PRELINK_INFO', '__PLK_TEXT_EXEC', '__PLK_DATA_CONST', '__PLK_LLVM_COV', '__PLK_LINKEDIT')
RELINK_ORDER = ('__TEXT', '__DATA_CONST', '__LASTDATA_CONST', '__TEXT_EXEC', '__KLD', '__LAST',
                *DATA_PARTS, '__PRELINK_TEXT', *MARKERS, '__LINKINFO')
RENAME_CSTRING = '-Wl,-rename_section,__TEXT,__cstring,__TEXT_EXEC,__cstring'
DISK_IMAGES = ('com.apple.driver.DiskImages', *(f'com.apple.driver.DiskImages.{name}' for name in (
    'FileBackingStore', 'KernelBacked', 'RAMBackingStore', 'ReadWriteDiskImage', 'UDIFDiskImage',
)))


def round_page(size):
    return (size + PAGE - 1) & -PAGE


def kernel_segments(data):
    segments = [segment_at(data, pos, length) for cmd, pos, length in load_commands(data) if cmd == 0x19]
    return {seg['name']: seg for seg in segments}


def kernel_base(segments):
    """The collection base a linked kernel was laid out for: its __TEXT starts one page above the mach header."""
    return segments['__TEXT']['va'] - PAGE


def use_kernel_base(segments):
    """Make BASE the kernel's own base for this run (kc-build.py, kc_emit.py read kc_layout.BASE)."""
    global BASE
    BASE = kernel_base(segments)
    return BASE


def prelink_info(kc):
    segment = next(seg for seg in kc.segments if seg['name'] == '__PRELINK_INFO')
    section = next(sec for sec in segment['sections'] if sec['name'] == '__info')
    return plistlib.loads(kc.section_data(section).split(b'\0', 1)[0])


def dependency_closure(info, roots, excluded=()):
    libraries = {entry['CFBundleIdentifier']: entry.get('OSBundleLibraries', {}) for entry in info}
    excluded = set(excluded)
    seen, pending = set(), set(roots) - excluded
    while pending:
        identifier = pending.pop()
        if identifier in libraries:
            seen.add(identifier)
            pending.update(lib for lib in libraries[identifier] if lib not in seen and lib not in excluded)
    return seen


class Layout:
    def __init__(self, kc, descriptors, keep):
        self.kc = kc
        self.top = {seg['name']: self.span(seg) for seg in kc.segments}
        self.apple = {seg['name']: self.span(seg) for seg in kc.macho('com.apple.kernel')['segments'] if seg['size']}
        roots = set(keep)
        excluded = set()
        for path in descriptors:
            descriptor = json.loads(path.read_text())
            roots.update(descriptor.get('libraries', {}))
            excluded.update(descriptor.get('stands_in_for', ()))
        info = prelink_info(kc)['_PrelinkInfoDictionary']
        self.libraries = {entry['CFBundleIdentifier']: entry.get('OSBundleLibraries', {}) for entry in info}
        self.kept = dependency_closure(info, roots, excluded) & kc.entries.keys()
        self.held = self.kept | (excluded & kc.entries.keys()) | {kc_move.KERNEL}
        print(f'{len(self.kept)} kexts may be kept')
        spans = {name: {seg['name']: self.span(seg) for seg in kc.macho(name)['segments']
                        if seg['size'] and seg['name'] != '__LINKEDIT'} for name in self.held}
        self.retained = sorted((*span, name) for name in self.kept for span in spans[name].values())
        self.code = {name: spans[name][kc_move.CODE] for name in self.kept if kc_move.CODE in spans[name]}
        self.others = [span for name in self.held - self.kept for span in spans[name].values()]
        self.places = {}

    def span(self, seg):
        start = seg['va'] - self.kc.base
        return start, start + seg['size']

    def under(self, spans):
        """The kept kexts whose code lies under the kernel's SPANS, no longer retained there: they get another place."""
        moves = {name: (low, high - low) for name, (low, high) in self.code.items()
                 if any(start < high and low < end for start, end in spans)}
        self.retained = [row for row in self.retained if row[2] not in moves or row[:2] != self.code[row[2]]]
        return moves

    def place(self, moves, spans, text):
        """New places for MOVES below TEXT, the start of the kernel's __TEXT_EXEC. XNU maps the kexts' code from the
        collection's __TEXT_EXEC to the kernel's (arm_vm_init.c segPLKTEXTEXECB), not the pages after it."""
        taken = [(low, high) for low, high, _ in self.retained] + self.others + spans
        self.places = kc_move.choose_places(moves, (self.top['__TEXT_EXEC'][0], text), taken)
        for name, at in sorted(self.places.items()):
            start, size = moves[name]
            print(f'{name}: code {start:#x}-{start + size:#x} goes to {at:#x}, out of the kernel\'s')
            self.retained.append((at, at + size, name))
        self.retained.sort()

    def relink(self, segments):
        sizes = {name: seg['size'] for name, seg in segments.items()}
        cstring = sum(sec['size'] for sec in segments['__TEXT']['sections'] if sec['name'] == '__cstring')
        if cstring:
            sizes['__TEXT'] = round_page(sizes['__TEXT'] - cstring)
            sizes['__TEXT_EXEC'] = round_page(sizes['__TEXT_EXEC'] + cstring)
        reserved = {name: round_page(size + (GROWTH_BY_SEGMENT.get(name, GROWTH) if name in GROWABLE else 0))
                    for name, size in sizes.items()}
        starts = {name: self.apple[name][0] for name in ('__DATA_CONST', '__LASTDATA_CONST', '__KLD', '__LAST', '__LINKINFO')}
        starts['__TEXT'] = PAGE
        starts['__PRELINK_TEXT'] = self.top['__PRELINK_INFO'][0]
        text = starts['__KLD'] - reserved['__TEXT_EXEC']
        moves = self.under([(text, starts['__KLD'])])
        starts['__TEXT_EXEC'], reserved['__TEXT_EXEC'] = self.text_room(starts['__KLD'], text, reserved['__TEXT_EXEC'])
        self.place(moves, [], starts['__TEXT_EXEC'])
        cursor = self.apple['__BOOTDATA'][1]
        for name in reversed(DATA_PARTS):
            cursor -= reserved[name]
            starts[name] = cursor
        marker = round_page(self.apple['__BOOTDATA'][1])
        starts.update((name, marker + i * PAGE) for i, name in enumerate(MARKERS))
        self.check(starts, reserved, sizes)
        return starts

    def text_room(self, kld, start, reserved):
        """The reference kernel only estimates the series of the day. Pages the kept kexts leave below
        the estimate go to the kernel's __TEXT_EXEC: its window ends at __KLD either way, so a series
        that outgrew reference + GROWTH still links (2026-12-08: 0xad0000 against 0xabc000 + 0x10000)."""
        lowest = max([self.top['__TEXT_EXEC'][0],
                      *(round_page(high) for low, high, kext in self.retained if low < kld)])
        if start > lowest:
            reserved += start - lowest
            start = lowest
        return start, reserved

    def linked(self, segments):
        sizes = {name: seg['size'] for name, seg in segments.items()}
        base = kernel_base(segments)
        starts = {name: seg['va'] - base for name, seg in segments.items()}
        spans = [(starts[name], starts[name] + size) for name, size in sizes.items() if size and name != '__LINKEDIT']
        self.place(self.under(spans), spans, starts['__TEXT_EXEC'])
        self.check(starts, sizes, sizes)
        if starts['__TEXT'] != PAGE or starts['__DATA_CONST'] != self.top['__DATA_CONST'][0]:
            raise ValueError('linked kernel has incompatible __TEXT or __DATA_CONST start')
        if starts['__LINKINFO'] != self.apple['__LINKINFO'][0]:
            raise ValueError('linked kernel has an incompatible __LINKINFO start')
        return starts

    def check(self, starts, reserved, actual):
        const = self.top['__DATA_CONST']
        exec_range = self.top['__TEXT_EXEC']
        data = self.top['__PRELINK_INFO'][0], self.top['__DATA'][1]
        regions = {
            '__TEXT': (PAGE, self.top['__PRELINK_TEXT'][1]),
            '__DATA_CONST': const, '__LASTDATA_CONST': const,
            '__TEXT_EXEC': exec_range, '__KLD': exec_range, '__LAST': exec_range,
            '__KLDDATA': data, '__DATA': data, '__BOOTDATA': self.top['__DATA'],
            '__LINKINFO': self.apple['__LINKINFO'],
        }
        occupied = []
        failed = False
        for name, (low, high) in regions.items():
            start, end = starts[name], starts[name] + reserved[name]
            hits = sorted({kext for a, b, kext in self.retained if a < end and start < b}) if end > start else []
            fits = low <= start <= end <= high and not hits
            print(f'{name:18} {start:#10x}-{end:#10x} ours {actual[name]:#9x} {"ok" if fits else "CONFLICT"}'
                  + (f' kexts {hits[:4]}' if hits else ''))
            failed |= not fits
            if end > start:
                occupied.append((start, end, name))
        occupied.sort()
        for (_, end, left), (start, _, right) in zip(occupied, occupied[1:]):
            if start < end:
                print(f'overlap {left} / {right}')
                failed = True
        if starts['__KLDDATA'] < data[0] + 0x100000:
            print('less than 1 MiB left for the pruned prelink info')
            failed = True
        if failed:
            raise ValueError('layout does not fit')
        print(f'kc-layout: DATA_CONST_START={const[0]:#x} DATA_START={starts["__KLDDATA"]:#x}; '
              f'kext __DATA from {starts["__PRELINK_DATA"]:#x}')

    def move(self, path):
        """Rewrite the collection at PATH, the one checked, with the kexts at their new places."""
        if self.places:
            path.write_bytes(kc_move.move(self.kc, self.libraries, self.kept, self.held, self.places))

    def write(self, shell, starts, kernel):
        flags = ' '.join(f'-Wl,-segaddr,{name},{BASE + starts[name]:#x}' for name in RELINK_ORDER)
        script = f'# Generated by tooling/kc/kc_layout.py\nprintf \'%s\\n\' \'{RENAME_CSTRING} {flags}\'\n'
        addresses = {
            'DATA_CONST_START': self.top['__DATA_CONST'][0],
            'DATA_START': starts['__KLDDATA'],
            'base_kc_sha256': hashlib.sha256(self.kc.data).hexdigest(),
            'layout_reference_kernel_sha256': hashlib.sha256(kernel).hexdigest(),
        }
        with TemporaryDirectory(dir=shell.parent) as staging:
            staged = Path(staging) / shell.name
            staged.write_text(script)
            staged.with_suffix('.json').write_text(json.dumps(addresses) + '\n')
            staged.replace(shell)
            staged.with_suffix('.json').replace(shell.with_suffix('.json'))
        print('wrote', shell, 'and', shell.with_suffix('.json'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kc', type=Path)
    parser.add_argument('kernel', type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--check-linked', action='store_true')
    mode.add_argument('--write', type=Path, metavar='SEGADDRS.sh')
    parser.add_argument('--move', action='store_true',
                        help='with --check-linked: rewrite KC with the code of the kept kexts out of the kernel (kc_move.py)')
    parser.add_argument('--natives', type=Path, help='directory of native descriptors')
    parser.add_argument('--native', type=Path, nargs='*', default=(), help='individual native descriptors')
    parser.add_argument('--base', type=lambda value: int(value, 0), default=LINK_BASE,
                        help=f'collection base the --write plan links at (default {LINK_BASE:#x})')
    args = parser.parse_args()
    if args.write and args.write.suffix != '.sh':
        parser.error('--write needs a .sh path for the shell and JSON pair')
    if args.move and not args.check_linked:
        parser.error('--move needs --check-linked')
    global BASE
    BASE = args.base
    descriptors = list(args.native)
    if args.natives:
        descriptors.extend(sorted(args.natives.glob('*.json')))
    try:
        data = args.kernel.read_bytes()
        layout = Layout(Kernelcache(args.kc.read_bytes()), descriptors,
                        (HERE / 'kc-keep.txt').read_text().split() + list(DISK_IMAGES))
        segments = kernel_segments(data)
        if args.check_linked:
            layout.linked(segments)
            if args.move:
                layout.move(args.kc)
        else:
            starts = layout.relink(segments)
            if args.write:
                layout.write(args.write, starts, data)
    except (OSError, ValueError, KeyError, StopIteration, StructError) as error:
        print(f'KC layout: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
