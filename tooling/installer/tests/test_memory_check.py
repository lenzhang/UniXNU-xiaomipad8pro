#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The test of the free memory after wrong data (W-523): what it finds and does. Who asks for it is in test_transfer.py, and what the page
says in test_setup_server.py."""
import contextlib
import ctypes
import io
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'linux-build'))
import memory_check  # noqa: E402

BLOCK, PAGE = 1 << 20, 4096
LIBC = ctypes.CDLL
PLENTY = 1 << 40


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
        """One test, where nothing sets the gear of the DDR: as on a computer."""
        libc, room = Libc(cells, **options), iter([PLENTY] * blocks)
        said = io.StringIO()
        with mock.patch.multiple(memory_check, BLOCK=BLOCK, SECONDS=0, available=lambda: next(room, memory_check.SPARE),
                                 physical=lambda address: address), \
                mock.patch.object(ctypes, 'CDLL', lambda *args, **more: libc), contextlib.redirect_stdout(said), \
                mock.patch.object(memory_check.subprocess, 'run', side_effect=FileNotFoundError('/bin/busybox')):   # a computer may have one
            memory_check.begin(lambda test: test())
            memory_check.suspect()
        self.assertEqual((len(libc.mapped), sorted(libc.small)), (blocks, sorted(libc.mapped)))
        return libc, said.getvalue()

    def test_right_memory_is_given_back_whole(self):
        libc, said = self.check()
        self.assertEqual((sorted(libc.freed), libc.offline), (sorted(libc.mapped), []))
        self.assertRegex(said, r'^MEMORY 3 MiB of free memory tested with 2 patterns in \d+ s, DDR asked for 4761 MHz and seen at no gear: 0 wrong '
                               r'lines of 64 bytes, 0.00 per GB written\nMEMORY ECC errors counted by the LLCC: not read: .*\n'
                               r'MEMORY DDR not set to 4224 MHz: .*\n$')
        self.assertEqual(set(libc.turns.values()), {1})

    def test_bad_cells_are_described_and_their_pages_taken_out_of_use(self):
        line = {5 * PAGE + 4032 + at: lambda byte: byte ^ 0xff for at in range(128)}   # the last line of a page, the first of the next
        libc, said = self.check(lambda block, turn: {1: {77: lambda byte: byte | 4}, 2: line}.get(block, {}))
        one, two = libc.mapped[1], libc.mapped[2] + 5 * PAGE
        self.assertEqual(sorted(libc.offline), sorted((page, PAGE, 101) for page in (one, two, two + PAGE)))
        self.assertEqual(sorted(libc.freed), sorted(libc.mapped))
        self.assertIn('3 bad pages of 4 KiB in 2 ranges, taken out of use until the next start; ', said)
        self.assertIn(': 5 wrong lines of 64 bytes, 794.73 per GB written\n', said)
        self.assertIn(f'MEMORY {one:#x} to {one + PAGE - 1:#x}: 1 bytes in 1 lines of 64, wrong in 1 patterns; bits that read 1 for 0: 0x04, '
                      '0 for 1: 0x00\n', said)
        self.assertIn(f'MEMORY {two:#x} to {two + 2 * PAGE - 1:#x}: 128 bytes in 2 lines of 64, wrong in 2 patterns; bits that read 1 for 0: '
                      '0xff, 0 for 1: 0xff\n', said)

    def test_the_report_tells_the_kinds_of_error_apart(self):
        """Two lines that kept what was there, a half of one, one of another block, and a cell."""
        def cells(block, turn):
            if not block or not turn:
                return {}
            keep, other = (lambda byte: byte ^ 0xff), (lambda byte: byte ^ 0xa5)   # before the second pattern of a pair was its inverse
            return {**{at: keep for at in (*range(64, 192), *range(5000, 5032))}, **{at: other for at in range(8192, 8256)}, 9000: lambda byte: byte ^ 8}
        said = self.check(cells, blocks=2)[1]
        self.assertIn('the wrong lines held: the old content 2, old and new content 1, another pattern 1, something else 1; 0 came otherwise', said)
        self.assertIn(': 5 wrong lines of 64 bytes, 1192.09 per GB written\n', said)
        self.assertRegex(said, r'pages in each GiB of addresses: \d+: 3\n')

    def test_new_memory_held_zeros(self):
        said = self.check(lambda block, turn: {at: lambda byte: 0 for at in range(64)} if (block, turn) == (0, 0) else {})[1]
        self.assertIn('the wrong lines held: the old content 1; 0 came', said)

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
        self.assertIn('1 bad pages of 4 KiB in 1 ranges, taken out of use until the next start, in 1 places with the 32 MiB around them; ', said)

    def test_it_never_ends_the_run_nor_keeps_the_memory(self):
        def breaks(block, turn):
            if turn:
                raise OSError('no')
            return {}
        libc, said = self.check(breaks)
        self.assertEqual(sorted(libc.freed), sorted(libc.mapped))
        self.assertIn('MEMORY not tested: OSError: no', said)

    def test_pages_of_files_that_are_not_on_the_storage_yet_are_not_free(self):
        """The tablet of GitHub issue #39 as the kernel killed the installer there: nearly all that MemAvailable names was of that kind."""
        meminfo = 'MemTotal: 23613240 kB\nMemFree: 130308 kB\nMemAvailable: 1900000 kB\nDirty: 1880324 kB\nWriteback: 37696 kB\nHugePages_Total: 0\n'
        with mock.patch('builtins.open', mock.mock_open(read_data=meminfo)):
            self.assertLess(memory_check.available(), 0)

    def test_a_block_is_taken_only_with_room_for_those_of_the_others(self):
        room = memory_check.SPARE + 4 * BLOCK
        for free, taken in ((room + 1, 1), (room, 0)):
            libc, left = Libc(lambda block, turn: {}), iter([free])
            with mock.patch.multiple(memory_check, BLOCK=BLOCK, SECONDS=0, available=lambda: next(left, 0)), \
                    mock.patch.object(memory_check.os, 'cpu_count', lambda: 4), \
                    mock.patch.object(ctypes, 'CDLL', lambda *args, **more: libc), contextlib.redirect_stdout(io.StringIO()):
                memory_check.test()
            self.assertEqual(len(libc.mapped), taken)

    def test_further_patterns_until_the_time_is_over(self):
        clock = iter(range(0, 1000, 5))
        with mock.patch.object(memory_check, 'time', mock.Mock(monotonic=lambda: next(clock))):
            libc = Libc(lambda block, turn: {})
            room = iter([PLENTY])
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
        self.assertEqual(tested, [memory_check.settle] * 2)


class Gears(unittest.TestCase):
    """After wrong data the DDR runs slower (W-532). FOUND: the wrong lines at each gear. The tablet's files are in a folder."""

    def run_at(self, found, mark=b'', knob=True):
        folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, folder)
        self.said, order, tests = io.StringIO(), folder / 'order', []
        if knob:
            order.write_text('')
        if mark is not None:
            (folder / 'mem').write_bytes(mark + bytes(5000))

        def test():
            tests.append((memory_check.gear, order.read_text() if knob else None))
            return found[memory_check.gear]
        with mock.patch.multiple(memory_check, test=test, gear=4761, settled=0, MARK=folder / 'mem', SLOWER=order if knob else folder / 'no/order'), \
                contextlib.redirect_stdout(self.said):
            self.addCleanup(memory_check.begin, None)
            memory_check.begin(lambda test: test())
            self.addCleanup(memory_check.waiting.clear)
            self.start = memory_check.gear
            memory_check.suspect()
            self.left_out = memory_check.left_out()
            return memory_check.gear, order.read_text() if knob else None, tests

    def test_slower_until_the_memory_is_right(self):
        self.assertEqual(self.run_at({4761: 80, 4224: 0}), (4224, '4224', [(4761, ''), (4224, '4224')]))
        self.assertEqual(self.run_at({4761: 80, 4224: 7, 3187: 0})[:2], (3187, '3187'))

    def test_one_gear_slower_also_where_the_test_finds_nothing(self):
        """A few wrong lines in an hour are not there in every quarter of a minute."""
        self.assertEqual(self.run_at({4761: 0, 4224: 0})[:2], (4224, '4224'))

    def test_where_no_gear_is_right_it_never_runs_faster_again(self):
        """macOS is told the one with the fewest wrong lines (test_what_macos_is_told)."""
        self.assertEqual(self.run_at({4761: 80, 4224: 9, 3187: 4, 2092: 6})[:2], (2092, '2092'))
        self.assertEqual(self.left_out, (0, 3187))
        self.assertEqual(self.run_at({4761: 5, 4224: 5, 3187: 5, 2092: 5})[:2], (2092, '2092'))

    def tablet(self, runs, asked=''):
        """A tablet whose DDR runs at RUNS MHz with nothing asked for, and then at what was. Returns (the orders given, its counters' reader)."""
        folder, orders, ticks = Path(tempfile.mkdtemp()), [], dict.fromkeys(memory_check.TABLE, 0)
        self.addCleanup(shutil.rmtree, folder)
        self.addCleanup(memory_check.waiting.clear)
        self.said = io.StringIO()
        ticks[4761] = 5   # of the start, before the kernel

        def ran():
            order = (folder / 'order').read_text()
            if order and order != (orders or [''])[-1]:
                orders.append(order)
            ticks[int(order or runs)] += 1
            return dict(ticks)
        (folder / 'order').write_text(asked)
        (folder / 'mem').write_bytes(bytes(5000))
        patch = mock.patch.multiple(memory_check, ran=ran, gear=4761, settled=0, crashed=False, doubtful=False, MARK=folder / 'mem',
                                    SLOWER=folder / 'order')
        patch.start()
        self.addCleanup(patch.stop)
        sleep = mock.patch.object(memory_check.time, 'sleep')
        sleep.start()
        self.addCleanup(sleep.stop)
        return lambda: (ran(), orders)[1]

    def test_it_never_asks_for_a_faster_gear_than_the_one_that_runs(self):
        """GitHub issue #56: 3187 MHz from the start, and nothing had asked for it."""
        for earlier in ('', '4224\n'):
            with self.subTest(earlier=earlier), contextlib.redirect_stdout(self.said if hasattr(self, 'said') else io.StringIO()):
                orders = self.tablet(3187)
                with mock.patch.object(memory_check, 'test', lambda: {3187: 1286, 2092: 0}[memory_check.gear if orders() else 3187]):
                    memory_check.begin(lambda test: test(), earlier=earlier)
                    self.assertEqual(orders(), [])
                    memory_check.suspect()
                self.assertEqual((orders(), memory_check.gear, memory_check.left_out()), (['2092'], 2092, (0, 2092)))
            mock.patch.stopall()

    def test_a_signal_that_wrong_memory_brings_makes_it_slower_and_each_run_doubtful(self):
        for code in (132, 135, 139):
            with self.subTest(code=code):
                orders = self.tablet(3187)
                with contextlib.redirect_stdout(self.said):
                    self.assertIs(memory_check.ended(code), True)
                    for _ in range(2):   # the user may leave the first one for another network
                        memory_check.begin(None)
                        self.assertTrue(memory_check.doubtful)
                self.assertEqual((orders(), memory_check.gear, memory_check.left_out()), (['2092'], 2092, (0, 2092)))
                self.assertIn('with the DDR at 3187 MHz\nMEMORY DDR asked for 2092 MHz from now on\n', self.said.getvalue())

    def test_other_ends_say_nothing_about_the_memory(self):
        for code in (None, 0, 1, 137, 143, 245):
            with self.subTest(code=code):
                orders = self.tablet(4761)
                with contextlib.redirect_stdout(self.said):
                    self.assertIsNone(memory_check.ended(code))
                    memory_check.begin(None)
                self.assertEqual((orders(), memory_check.doubtful, memory_check.left_out(), 'ended by' in self.said.getvalue()), ([], False, (0, 0), False))

    def test_one_crash_after_another_ends_at_the_slowest_gear(self):
        """Each time a new program, which knows nothing but what the counters say."""
        orders, seen = self.tablet(4761), []
        with contextlib.redirect_stdout(self.said):
            for _ in range(5):
                memory_check.gear, memory_check.settled = 4761, 0
                seen.append((memory_check.ended(135), memory_check.gear, memory_check.settled))
        self.assertEqual(seen, [(True, 4224, 4224), (True, 3187, 3187), (True, 2092, 2092), (False, 2092, 2092), (False, 2092, 2092)])
        self.assertEqual(orders(), ['4224', '3187', '2092'])
        self.assertIn('no slower gear than 2092 MHz', self.said.getvalue())

    def test_a_crash_without_the_knob_leaves_macos_free(self):
        self.tablet(4761)
        with contextlib.redirect_stdout(self.said), mock.patch.object(memory_check, 'SLOWER', '/no/order'):
            self.assertIs(memory_check.ended(139), False)
        self.assertEqual((memory_check.gear, memory_check.left_out()), (4761, (0, 0)))

    def test_without_the_knob_the_memory_is_tested_all_the_same(self):
        self.assertEqual(self.run_at({4761: 80}, knob=False), (4761, None, [(4761, None)]))
        self.assertIn('MEMORY DDR not set to 4224 MHz: ', self.said.getvalue())

    def test_the_gear_android_leaves_out_is_not_used_from_the_start(self):
        """abl of OS4.0.5: the 8 bytes after ddr_freq=, in kHz as in the table."""
        self.assertEqual(self.run_at({4224: 0, 3187: 0}, b'ddr_freq=4761000')[2], [(4224, '4224'), (3187, '3187')])
        self.assertEqual(self.start, 4224)
        self.assertIn('leaves out on this tablet: 4761\n', self.said.getvalue())
        self.assertEqual(self.run_at({4761: 0, 4224: 0}, b'ddr_freq=3686000')[2][0], (4761, ''))   # the top one is no other than before
        self.run_at({4761: 0, 4224: 0})
        self.assertIn('leaves out on this tablet: none\n', self.said.getvalue())
        self.run_at({4761: 0, 4224: 0}, None)
        self.assertNotIn('leaves out', self.said.getvalue())


    def test_what_macos_is_told(self):
        """(the gear of Android's mark, the gear the test settled at), 0: nothing (W-540)."""
        right = dict.fromkeys(memory_check.GEARS, 0)
        for found, mark, knob, told in (
                ({**right, 4761: 80}, b'', True, (0, 4224)), ({**right, 4761: 80, 4224: 7}, b'', True, (0, 3187)),
                ({4761: 5, 4224: 5, 3187: 5, 2092: 5}, b'', True, (0, 0)),       # no gear is better than the top one
                ({4761: 80}, b'', False, (0, 0)),                                # it ran at the top one all the time
                (right, b'ddr_freq=3686000', True, (3686, 4224)),
                (right, b'ddr_freq=4761000', True, (4761, 3187)),                # already at 4224 when the data came out wrong
                (right, b'ddr_freq=4000000', True, (0, 4224)), (right, None, True, (0, 4224))):
            with self.subTest(found=found, mark=mark):
                self.run_at(found, mark, knob)
                self.assertEqual(self.left_out, told)
        self.run_at(right, b'ddr_freq=4000000')
        self.assertEqual(self.said.getvalue().count('4000, which is no gear of this DDR: ignored\n'), 1)

    def test_what_an_unfinished_run_settled_at_counts_from_the_start(self):
        """(the file's text, Android's mark) -> (the gear from the start, what the knob was asked for, what macOS is told)."""
        folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, folder)
        self.addCleanup(memory_check.waiting.clear)
        ignored = 'which is no gear of this DDR: ignored\n'
        for text, mark, want, lines in (
                ('4224\n', b'', (4224, '4224', (0, 4224)), 0), ('3187\n', b'ddr_freq=4761000', (3187, '3187', (4761, 3187)), 0),
                ('', b'', (4761, '', (0, 0)), 0), ('4000\n', b'', (4761, '', (0, 0)), 1), ('\ufffd\0x', b'', (4761, '', (0, 0)), 1),
                ('-4224', b'', (4761, '', (0, 0)), 1)):
            (folder / 'mem').write_bytes(mark + bytes(5000))
            (folder / 'order').write_text('')
            with self.subTest(text=text), contextlib.redirect_stdout(io.StringIO()) as said, \
                    mock.patch.multiple(memory_check, gear=4761, settled=0, MARK=folder / 'mem', SLOWER=folder / 'order'):
                memory_check.begin(None, earlier=text)
                self.assertEqual((memory_check.gear, (folder / 'order').read_text(), memory_check.left_out()), want)
                self.assertEqual((said.getvalue().count(ignored), 'unfinished run' in said.getvalue()), (lines, bool(text)))

    def test_a_right_tablet_tells_macos_nothing_and_a_mark_alone_is_no_test(self):
        folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, folder)
        self.addCleanup(memory_check.waiting.clear)
        for mark, told in ((b'', (0, 0)), (b'ddr_freq=4761000', (4761, 0)), (b'ddr_freq=0000000', (0, 0))):
            (folder / 'mem').write_bytes(mark + bytes(5000))
            with mock.patch.multiple(memory_check, gear=4761, settled=0, MARK=folder / 'mem', SLOWER=folder / 'order'), \
                    contextlib.redirect_stdout(io.StringIO()):
                memory_check.begin(None)
                self.assertEqual(memory_check.left_out(), told)


class DoneAgain(unittest.TestCase):
    """What came out wrong is done again until it is right (W-532)."""

    def setUp(self):
        self.repaired, self.said = [], io.StringIO()
        for context in (contextlib.redirect_stdout(self.said), mock.patch.object(memory_check, 'test', lambda: None),
                        mock.patch.object(memory_check, 'forget_pages', lambda fd=None: self.repaired.append('forget'))):
            context.__enter__()
            self.addCleanup(context.__exit__, None, None, None)
        memory_check.begin(lambda test: test(), lambda: self.repaired.append('again'))
        self.addCleanup(memory_check.waiting.clear)
        self.addCleanup(memory_check.begin, None)

    def step(self, *outcomes):
        """A step with these OUTCOMES one after the other; an exception is raised. self.made: how many it has had."""
        left, self.made = iter(outcomes), 0

        def make():
            self.made += 1
            result = next(left)
            if isinstance(result, BaseException):
                raise result
            return result
        return make

    def test_a_right_tablet_does_each_step_once_and_hears_of_every_failure(self):
        self.assertEqual(memory_check.until_right('x', self.step('one'), same=str), 'one')
        with self.assertRaisesRegex(OSError, 'full'):
            memory_check.until_right('x', self.step(OSError('disk full'), 'two'))
        self.assertEqual((self.made, self.repaired, self.said.getvalue()), (1, [], ''))

    def test_without_a_run_nothing_is_doubtful(self):
        memory_check.waiting.clear()
        memory_check.suspect()
        self.assertFalse(memory_check.doubtful)

    def test_after_wrong_data_a_step_that_fails_is_made_again(self):
        memory_check.suspect()
        self.assertEqual(memory_check.until_right('volumes', self.step(OSError('no'), SystemExit('checksum mismatch at block 7'), 'three')), 'three')
        self.assertEqual(self.repaired, ['again', 'forget'] * 2)
        self.assertIn('AGAIN volumes: SystemExit: checksum mismatch at block 7\n', self.said.getvalue())
        with self.assertRaisesRegex(ValueError, '（volumes）.*keeps returning wrong data') as caught:
            memory_check.until_right('volumes', self.step(*[OSError('no')] * 20))
        self.assertEqual((self.made, str(caught.exception.__cause__)), (memory_check.TRIES, 'no'))
        for end in (InterruptedError('network change'), KeyboardInterrupt()):
            with self.assertRaises(type(end)):
                memory_check.until_right('volumes', self.step(end, 'two'))

    def test_a_result_nothing_can_check_must_come_out_twice(self):
        memory_check.suspect()
        for outcomes, made in ((('a', 'a'), 2), (('b', 'a', 'a'), 3), (('a', 'b', OSError('no'), 'c', 'b'), 5)):
            self.assertEqual(memory_check.until_right('kernel', self.step(*outcomes), same=str.upper), outcomes[-1])
            self.assertEqual(self.made, made)
        # A salt in the result: that must not stop an installation.
        self.assertEqual((memory_check.until_right('kernel', self.step(*'abcdefgh'), same=str.upper), self.made), ('d', 4))
        self.assertIn('AGAIN kernel: came out in 4 ways\n', self.said.getvalue())
        self.assertEqual(memory_check.until_right('kernel', self.step('a', *[OSError('no')] * 4, 'b'), same=str.upper), 'b')

    def test_a_step_in_which_the_first_wrong_data_shows_is_made_twice(self):
        outcomes = self.step('a', 'b', 'b')
        self.assertEqual(memory_check.until_right('kernel', lambda: memory_check.suspect() or outcomes(), same=str.upper), 'b')
        self.assertEqual(self.made, 3)

    def converge(self, *wrong):
        left, self.wrote = iter(wrong), []
        memory_check.converge('m', [1, 2, 3], lambda some: self.wrote.append(list(some)), lambda some: next(left, []))

    def test_only_what_is_wrong_is_written_again(self):
        self.converge()
        self.assertEqual((self.wrote, memory_check.doubtful, self.repaired), ([[1, 2, 3]], False, []))
        self.converge([1, 3], [3])
        self.assertEqual((self.wrote, memory_check.doubtful, self.repaired), ([[1, 2, 3], [1, 3], [3]], True, ['again'] * 2))

    def test_it_is_given_up_where_nothing_gets_better(self):
        rounds = memory_check.ROUNDS
        self.converge(*[[1, 2, 3]] * (rounds - 1), *[[1, 2]] * rounds, *[[2]] * rounds)
        self.assertEqual(len(self.wrote), 3 * rounds)
        with self.assertRaisesRegex(ValueError, 'keeps returning wrong data'):
            self.converge([1, 2], *[[2]] * (rounds + 1))
        self.assertEqual(len(self.wrote), rounds + 2)

    def test_pieces_on_a_disk_and_files(self):
        with tempfile.TemporaryDirectory() as folder:
            disk, file = Path(folder, 'disk'), Path(folder, 'boot.NEW')
            disk.write_bytes(bytes(30))
            left = [3]

            def spoil(fd=None):
                if left[0]:
                    left[0] -= 1
                    with open(disk, 'r+b') as out:
                        out.seek(21)
                        out.write(b'?')
            with open(disk, 'r+b', buffering=0) as out, mock.patch.object(memory_check, 'forget_pages', spoil):
                memory_check.written('store', out.fileno(), iter([(5, b'five'), (20, b'twenty')]))
            self.assertEqual(disk.read_bytes(), bytes(5) + b'five' + bytes(11) + b'twenty' + bytes(4))
            self.assertEqual(self.said.getvalue().count('AGAIN store: 1 pieces'), 3)
            for source in (disk, b'bytes'):
                copy, left = shutil.copyfileobj, [True]

                def torn(src, out, size):
                    copy(src, out, size) if not left else out.write(b'torn') and left.pop()
                with mock.patch.object(shutil, 'copyfileobj', torn):
                    memory_check.copied(source, file)
                self.assertEqual(file.read_bytes(), source if isinstance(source, bytes) else disk.read_bytes())
            self.assertEqual(self.said.getvalue().count('AGAIN boot: 1 pieces read back wrong'), 2)

    def test_the_words_fit_the_page(self):
        self.assertLess(len(memory_check.unreliable('x' * 24)), 420)   # setup_server.MAX_ERROR_DETAIL


if __name__ == '__main__':
    unittest.main()
