# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The tablet's free memory, tested once in a run of the installer after data came out wrong, and its bad pages taken out of use (W-523).

setup_server.py begins a run; whoever finds wrong data calls suspect(). Nothing is tested where no run was begun (a tool on a computer) or
where no data was wrong."""
from concurrent.futures import ThreadPoolExecutor
import ctypes
import mmap
import os
import time

BLOCK, PAGE, LINE = 32 << 20, 4096, 64
SPARE = 3 << 29   # stays free for what else runs meanwhile
SECONDS = 12   # further pairs of patterns until then: a weak cell does not fail each time
MOST = 8192   # bad pages that are described and taken out of use, in ranges of which the log gets SHOWN
SHOWN = 32
# madvise(2) on Linux. Single pages come from the scattered free ones first, where the files were that read wrong; huge ones would leave
# just those untested. SOFT_OFFLINE (root): what the page holds moves to another one, and the kernel never hands the page out again.
NO_HUGE_PAGES, SOFT_OFFLINE = 15, 101
waiting = []   # how this run shows its test, until the test is made


def begin(show):
    """A new run. SHOW(test) calls TEST and tells the user meanwhile."""
    waiting[:] = [show]


def suspect():
    """Data came out wrong. The first time in a run the free memory is tested; that never ends the run."""
    try:
        show = waiting.pop()
    except IndexError:
        return
    try:
        show(test)
    except Exception as error:
        print(f'MEMORY not tested: {type(error).__name__}: {error}', flush=True)


def available():
    with open('/proc/meminfo') as lines:
        return next(int(line.split()[1]) << 10 for line in lines if line.startswith('MemAvailable:'))


def physical(address):
    with open('/proc/self/pagemap', 'rb', buffering=0) as pages:
        return (int.from_bytes(os.pread(pages.fileno(), 8, address // PAGE * 8), 'little') & (1 << 55) - 1) * PAGE


def test():
    """Patterns in pairs, the second the inverse of the first, each written everywhere before it is read. A block's pattern is one
    byte, another than its neighbour's, so that a write which went astray shows too."""
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mmap.restype, libc.mmap.argtypes = ctypes.c_void_p, [ctypes.c_void_p, ctypes.c_size_t, *[ctypes.c_int] * 3, ctypes.c_long]
    libc.memset.argtypes, libc.memcmp.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_size_t], [ctypes.c_void_p] * 2 + [ctypes.c_size_t]
    libc.madvise.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
    libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    began, blocks, bad, once = time.monotonic(), [], {}, []

    def value(block, turn):
        return ((block // BLOCK + turn // 2) * 37 ^ turn % 2 * 0xff) & 0xff

    def take(_):
        while available() > SPARE:
            block = libc.mmap(None, BLOCK, mmap.PROT_READ | mmap.PROT_WRITE, mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS, -1, 0)
            if block == ctypes.c_void_p(-1).value:
                return
            libc.madvise(block, BLOCK, NO_HUGE_PAGES)
            fill(block, 0)
            blocks.append(block)

    def fill(block, turn):
        libc.memset(block, value(block, turn), BLOCK)

    def check(block, turn):
        right = value(block, turn)
        good, found = bytes([right]) * PAGE, False
        if ctypes.string_at(block, PAGE) == good and not libc.memcmp(block, block + PAGE, BLOCK - PAGE):
            return
        for page in range(block, block + BLOCK, PAGE):
            data = ctypes.string_at(page, PAGE)
            if data == good:
                continue
            found = True
            if page in bad or len(bad) < MOST:
                fault = bad.setdefault(page, dict(block=block, turns=0, places=set(), ones=0, zeros=0))
                fault['turns'] += 1
                for at in range(PAGE):
                    if data[at] != right:
                        fault['places'].add(at)
                        fault['ones'] |= data[at] & ~right
                        fault['zeros'] |= right & ~data[at]
        if not found:
            once.append(block)

    ranges, kept, turn = [], set(), 0
    try:
        with ThreadPoolExecutor(os.cpu_count()) as pool:
            list(pool.map(take, range(os.cpu_count())))
            while turn < 2 or turn % 2 or time.monotonic() - began < SECONDS:
                if turn:
                    list(pool.map(fill, blocks, [turn] * len(blocks)))
                list(pool.map(check, blocks, [turn] * len(blocks)))
                turn += 1
        for place, page in sorted((physical(page), page) for page in bad):
            fault = bad[page]
            if libc.madvise(page, PAGE, SOFT_OFFLINE):
                kept.add(fault['block'])   # stays ours, which keeps it from others too
            if not ranges or ranges[-1]['end'] != place:
                ranges.append(dict(start=place, turns=0, bytes=0, lines=0, ones=0, zeros=0))
            last = ranges[-1]
            last.update(end=place + PAGE, turns=max(last['turns'], fault['turns']), bytes=last['bytes'] + len(fault['places']),
                        lines=last['lines'] + len({at // LINE for at in fault['places']}),
                        ones=last['ones'] | fault['ones'], zeros=last['zeros'] | fault['zeros'])
    finally:
        for block in blocks:
            if block not in kept:
                libc.munmap(block, BLOCK)
    print(f'MEMORY {len(blocks) * BLOCK >> 20} MiB of free memory tested with {turn} patterns in {time.monotonic() - began:.0f} s: {len(bad)} bad '
          f'pages of 4 KiB in {len(ranges)} ranges, {len(kept)} blocks kept; {len(once)} times a block was wrong once and right when read again',
          flush=True)
    for last in ranges[:SHOWN]:
        print(f'MEMORY {last["start"]:#x} to {last["end"] - 1:#x}: {last["bytes"]} bytes in {last["lines"]} lines of 64, wrong in '
              f'{last["turns"]} patterns; bits that read 1 for 0: {last["ones"]:#04x}, 0 for 1: {last["zeros"]:#04x}', flush=True)
