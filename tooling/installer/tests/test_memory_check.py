#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The test of the free memory after wrong data (W-523): what it finds and does. Who asks for it is in test_transfer.py, and what the page
says in test_setup_server.py."""
import contextlib
import ctypes
import io
from pathlib import Path
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'linux-build'))
import memory_check  # noqa: E402

BLOCK, PAGE = 1 << 20, 4096
LIBC = ctypes.CDLL


class Libc:
    """The C library over memory with bad cells: CELLS(block, turn) -> {offset: what the cell makes of a byte}, or what the whole block
    holds more than it was given."""

    def __init__(self, cells, refuse=False):
        self.lib, self.cells, self.refuse = LIBC(None), cells, refuse
        self.mapped, self.small, self.freed, self.offline, self.turns = [], [], [], [], {}
        self.mmap, self.memcmp, self.memset = mock.Mock(side_effect=self.map), self.lib.memcmp, mock.Mock(side_effect=self.write)
        self.madvise, self.munmap = mock.Mock(side_effect=self.advise), mock.Mock(side_effect=self.free)

    def map(self, *args):
        self.lib.mmap.restype, self.lib.mmap.argtypes = ctypes.c_void_p, self.mmap.argtypes
        self.mapped.append(self.lib.mmap(*args))
        return self.mapped[-1]

    def write(self, block, value, size):
        ctypes.memset(block, value, size)
        self.turns[block] = self.turns.get(block, -1) + 1
        cells = self.cells(self.mapped.index(block), self.turns[block])
        if isinstance(cells, int):
            ctypes.memset(block, (value + cells) & 0xff, size)
            return
        for at, spoil in cells.items():
            cell = ctypes.c_ubyte.from_address(block + at)
            cell.value = spoil(cell.value)

    def advise(self, place, size, advice):
        if advice == 15:   # before the block is written
            assert (size, self.turns.get(place)) == (BLOCK, None)
            self.small.append(place)
            return 0
        self.offline.append((place, size, advice))
        return -1 if self.refuse else 0

    def free(self, block, size):
        self.freed.append(block)
        return self.lib.munmap(ctypes.c_void_p(block), ctypes.c_size_t(size))


class FreeMemory(unittest.TestCase):
    def check(self, cells=lambda block, turn: {}, blocks=3, **options):
        libc, room = Libc(cells, **options), iter([memory_check.SPARE + 1] * blocks)
        said = io.StringIO()
        with mock.patch.multiple(memory_check, BLOCK=BLOCK, SECONDS=0, available=lambda: next(room, memory_check.SPARE),
                                 physical=lambda address: address), \
                mock.patch.object(ctypes, 'CDLL', lambda *args, **more: libc), contextlib.redirect_stdout(said):
            memory_check.begin(lambda test: test())
            memory_check.suspect()
        self.assertEqual((len(libc.mapped), sorted(libc.small)), (blocks, sorted(libc.mapped)))
        return libc, said.getvalue()

    def test_right_memory_is_given_back_whole(self):
        libc, said = self.check()
        self.assertEqual((sorted(libc.freed), libc.offline), (sorted(libc.mapped), []))
        self.assertRegex(said, r'^MEMORY 3 MiB of free memory tested with 2 patterns in \d+ s: 0 bad pages of 4 KiB in 0 ranges, 0 blocks kept; '
                               r'0 times a block was wrong once and right when read again\n$')
        self.assertEqual(set(libc.turns.values()), {1})

    def test_bad_cells_are_described_and_their_pages_taken_out_of_use(self):
        line = {5 * PAGE + 4032 + at: lambda byte: byte ^ 0xff for at in range(128)}   # the last line of a page, the first of the next
        libc, said = self.check(lambda block, turn: {1: {77: lambda byte: byte | 4}, 2: line}.get(block, {}))
        one, two = libc.mapped[1], libc.mapped[2] + 5 * PAGE
        self.assertEqual(sorted(libc.offline), sorted((page, PAGE, 101) for page in (one, two, two + PAGE)))
        self.assertEqual(sorted(libc.freed), sorted(libc.mapped))
        self.assertIn('3 bad pages of 4 KiB in 2 ranges, 0 blocks kept', said)
        self.assertIn(f'MEMORY {one:#x} to {one + PAGE - 1:#x}: 1 bytes in 1 lines of 64, wrong in 1 patterns; bits that read 1 for 0: 0x04, '
                      '0 for 1: 0x00\n', said)
        self.assertIn(f'MEMORY {two:#x} to {two + 2 * PAGE - 1:#x}: 128 bytes in 2 lines of 64, wrong in 2 patterns; bits that read 1 for 0: '
                      '0xff, 0 for 1: 0xff\n', said)

    def test_a_write_that_went_astray_shows(self):
        """A whole block has another one's pattern, the same in each of its pages."""
        libc, said = self.check(lambda block, turn: 37 if block == 1 and not turn else {})
        self.assertIn(f'{BLOCK // PAGE} bad pages of 4 KiB in 1 ranges', said)
        values = [call.args[1] for call in libc.memset.call_args_list[:3]]
        self.assertEqual(len(set(values)), 3)
        by_block = {}
        for call in libc.memset.call_args_list:
            by_block.setdefault(call.args[0], []).append(call.args[1])
        self.assertEqual({first ^ second for first, second in by_block.values()}, {0xff})   # every bit both ways

    def test_a_page_the_kernel_will_not_retire_stays_ours(self):
        libc, said = self.check(lambda block, turn: {9: lambda byte: byte ^ 1} if block == 1 else {}, refuse=True)
        self.assertEqual(sorted(libc.freed), sorted([libc.mapped[0], libc.mapped[2]]))
        self.assertIn('1 bad pages of 4 KiB in 1 ranges, 1 blocks kept', said)

    def test_it_never_ends_the_run_nor_keeps_the_memory(self):
        def breaks(block, turn):
            if turn:
                raise OSError('no')
            return {}
        libc, said = self.check(breaks)
        self.assertEqual(sorted(libc.freed), sorted(libc.mapped))
        self.assertIn('MEMORY not tested: OSError: no', said)

    def test_further_patterns_until_the_time_is_over(self):
        clock = iter(range(0, 1000, 5))
        with mock.patch.object(memory_check, 'time', mock.Mock(monotonic=lambda: next(clock))):
            libc = Libc(lambda block, turn: {})
            room = iter([memory_check.SPARE + 1])
            with mock.patch.multiple(memory_check, BLOCK=BLOCK, available=lambda: next(room, 0)), \
                    mock.patch.object(ctypes, 'CDLL', lambda *args, **more: libc), contextlib.redirect_stdout(io.StringIO()) as said:
                memory_check.test()
        self.assertIn('tested with 6 patterns', said.getvalue())

    def test_once_in_a_run_and_never_without_one(self):
        tested = []
        memory_check.waiting.clear()
        memory_check.suspect()
        for _ in range(2):
            memory_check.begin(lambda test: tested.append(test))
            memory_check.suspect()
            memory_check.suspect()
        self.assertEqual(tested, [memory_check.test] * 2)


if __name__ == '__main__':
    unittest.main()
