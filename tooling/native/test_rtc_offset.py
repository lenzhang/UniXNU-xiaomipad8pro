#!/usr/bin/env python3
"""Tests of tooling/native/rtc-offset.py (the PMIC RTC's offset from the Mac's clock) and of usb-console.py's line stamps:
simulated RTC lines with delays and a held-back backlog, the exact line formats PianoPower prints, the 32-bit wrap, --pair.

    python3 tooling/native/test_rtc_offset.py
"""
import importlib.util
import io
import math
import random
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

HERE = Path(__file__).resolve().parent


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, HERE / file)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ro = load('rtc_offset', 'rtc-offset.py')
uc = load('usb_console', 'usb-console.py')


def line(t, count, rest='2026-11-11 08:00:00 UTC, offset 1794270000 from the SDAM cell', enabled=1, period=None):
    tag = f'[{period}s] ' if period is not None else ''
    return f'{t:.3f}\tPianoPower: {tag}rtc: {count} ({rest}), enabled {enabled}'


class Estimate(unittest.TestCase):
    def simulate(self, epoch, n, seed, backlog=0):
        """n reads at random phases: count = floor(t_read - epoch), the line arriving 2-300 ms later; backlog lines 40 s late."""
        rng = random.Random(seed)
        out, t = [], 1794300000.0 + rng.random()
        for i in range(n):
            t += 30 + rng.random()
            delay = 40.0 if i < backlog else rng.uniform(0.002, 0.3)
            out.append((t + delay, math.floor(t - epoch)))
        return out

    def test_within_a_second(self):
        for seed in range(50):
            epoch = 1794270000 + random.Random(seed).random() * 1000
            n, lo, hi = ro.estimate(self.simulate(epoch, 12, seed, backlog=2))
            # The kernel sets count + N at a moment whose true UTC is in [count + epoch, count + epoch + 1).
            self.assertLessEqual(abs(n - (epoch + 0.5)), 1.0, (seed, n, epoch))
            self.assertGreaterEqual(lo, epoch)
            self.assertGreater(hi, lo)

    def test_backlog_does_not_pull_it(self):
        samples = self.simulate(1794270000.25, 10, 7, backlog=5)
        n_all = ro.estimate(samples)[0]
        n_live = ro.estimate(samples[5:])[0]
        self.assertEqual(n_all, n_live)

    def test_rounding(self):
        self.assertEqual(ro.estimate([(1000.0, 0)])[0], 1001)    # 1000.0 + 0.5 -> 1000.5 -> 1001 (half up)
        self.assertEqual(ro.estimate([(1000.49, 0)])[0], 1001)
        self.assertEqual(ro.estimate([(999.49, 0)])[0], 1000)

    def test_u32(self):
        self.assertEqual(ro.as_u32(-256), (1 << 32) - 256)   # count ahead of UTC
        self.assertEqual(ro.as_u32(1794355200 - 0xffffffff), 1794355201)
        self.assertEqual(ro.as_u32(1794270000), 1794270000)
        with self.assertRaises(SystemExit):
            ro.as_u32(1 << 32)


class Parse(unittest.TestCase):
    def test_ignores_nonfinite_stamps_and_invalid_counter(self):
        valid = line(1794355200, 85432100)
        _, body = valid.split('\t')
        invalid = [f'{stamp}\t{body}' for stamp in ('nan', '+inf', '-inf', '1e999')]
        invalid += [line(1794355200, 1 << 32), valid.replace('enabled 1', 'enabled 10')]
        self.assertEqual(ro.parse(invalid + [valid]), ro.parse([valid]))

    def test_formats(self):
        text = [
            line(1794355200.120, 85432100),
            line(1794355230.050, 85432130, period=30),
            line(1794355260.0, 85432160, rest='+ offset 0 from the SDAM cell = 85432160, year 1972: not a date, measure piano-rtc-offset'),
            line(1794355290.0, 85432190, rest='no offset: the SDAM cell does not read and there is no piano-rtc-offset', enabled=0),
            line(1794355320.0, 85432220, rest='2026-11-11 08:02:00 UTC, offset 1708923100 from piano-rtc-offset'),
            '1794355321.000\tPianoPower: rtc: not read (EN_CTL read failed)',
            '1794355322.000\tPianoPower: rtc: RTC_RW APID 97 (owner EE 0) type 0xb subtype 0x7 EN_CTL 0x80; SDAM APID 113',
            'no tab here rtc: 5 (x), enabled 1',
        ]
        got = ro.parse(text)
        self.assertEqual([g[1] for g in got], [85432100, 85432130, 85432160, 85432190, 85432220])
        self.assertEqual(got[0][2:], (1794270000, 'the SDAM cell', True))
        self.assertEqual(got[2][2:4], (0, 'the SDAM cell'))
        self.assertEqual(got[3][2:], (None, None, False))
        self.assertEqual(got[4][2:4], (1708923100, 'piano-rtc-offset'))
        self.assertAlmostEqual(got[1][0], 1794355230.050)


class Main(unittest.TestCase):
    def run_tool(self, *args):
        return subprocess.run([sys.executable, str(HERE / 'rtc-offset.py'), *args], capture_output=True, text=True)

    def test_pair(self):
        r = self.run_tool('--pair', '85432100', '2026-11-11T08:00:00Z')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(f'piano-rtc-offset={1794384000 - 85432100}', r.stdout)
        self.assertIn('--rtc-offset', r.stdout)

    def test_file(self):
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / 'x-port0.times.txt'
            f.write_text('\n'.join(line(1794355200.3 + 30 * i, 85432100 + 30 * i) for i in range(6)) + '\n')
            r = self.run_tool(str(f))
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('6 rtc lines', r.stdout)
            self.assertIn(f'piano-rtc-offset={1794355200 - 85432100 + 1}', r.stdout)   # 0.3 + 0.5 rounds up
            self.assertIn('the kext used offset 1794270000 from the SDAM cell', r.stdout)

    def test_stopped_samples_cannot_bias_enabled_samples(self):
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / 'x-port0.times.txt'
            f.write_text('\n'.join([
                line(1794355199, 85433100, enabled=0),
                line(1794355200.3, 85432100, rest='no offset: the SDAM cell does not read'),
                line(1794355230.5, 85432130, rest='offset 1794270000 from piano-rtc-offset'),
                line(1794355260, 85434100, enabled=0),
            ]) + '\n')
            r = self.run_tool(str(f))
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('2 rtc lines', r.stdout)
            self.assertIn('2 of 4', r.stdout)
            self.assertIn(f'piano-rtc-offset={1794355200 - 85432100 + 1}', r.stdout)
            self.assertIn('last line: count 85432130', r.stdout)

    def test_no_offset_suggested_when_counter_is_stopped(self):
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / 'x-port0.times.txt'
            f.write_text(line(1794355200, 85432100, enabled=0) + '\n')
            r = self.run_tool(str(f))
            self.assertNotEqual(r.returncode, 0)
            self.assertIn('no enabled RTC samples', r.stderr)
            self.assertNotIn('piano-rtc-offset=', r.stdout)
            self.assertNotIn('--rtc-offset', r.stdout)

    def test_pair_rejects_out_of_range_counts(self):
        for count in (-1, 1 << 32):
            with self.subTest(count=count):
                r = self.run_tool('--pair', str(count), '1794355200')
                self.assertNotEqual(r.returncode, 0)
                self.assertNotIn('piano-rtc-offset=', r.stdout)

    def test_no_lines(self):
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / 'x-port0.times.txt'
            f.write_text('1.0\thello\n')
            r = self.run_tool(str(f))
            self.assertNotEqual(r.returncode, 0)


class KernelPatch(unittest.TestCase):
    """k27 0060 (amended 2026-12-09): the kernel reads the SDAM offset cell through piano_rtc_read_offset (two reads agree), not
    with one observer read; the behaviour itself is tested in package/PianoPower/tests/power_host.cpp."""

    def test_patch_reads_the_cell_stably_and_header_is_pmicrtc(self):
        root = HERE.parents[1]
        patch = next((root / 'patches' / 'k27').glob('0060-*.patch')).read_text()
        self.assertIn('piano_rtc_read_offset(piano_rtc_spmi_read', patch)
        self.assertIn('piano_rtc_pick(', patch)
        self.assertNotIn('piano_rtc_spmi_read((void *)(uintptr_t)sdam, PIANO_RTC_SDAM_OFFSET', patch)
        header = (root / 'package' / 'PianoPower' / 'PmicRtc.h').read_text().splitlines()
        part = patch.split('+++ b/osfmk/arm64/piano_rtc.h\n', 1)[1].split('\n-- \n', 1)[0].splitlines()[1:]
        self.assertEqual([l[1:] for l in part], header)


def board_clock_answer(built, read):
    """ArmDTPlatform::getGMTTimeOfDay (drivers/ArmDTPlatform/ArmDTPlatform.cpp): the version-string floor `built`, or the registered
    board clock's seconds when read(&now) == 0 and now >= built. `read` is None (nothing registered) or a function returning
    (status, seconds)."""
    if read is not None:
        status, now = read()
        if status == 0 and now >= built:
            return now
    return built


def version_floor(version):
    """versionSeconds() of that file: the version string's date read as UTC (the time zone token skipped), less one day."""
    import calendar
    import re
    m = re.search(r': \w{3} (\w{3}) +(\d+) (\d+):(\d+):(\d+) \S+ (\d{4});', version)
    mon = 'Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec'.split().index(m.group(1)) + 1
    day, hh, mm, ss, year = (int(m.group(i)) for i in (2, 3, 4, 5, 6))
    return calendar.timegm((year, mon, day, hh, mm, ss)) - 86400


class BoardClockRegistration(unittest.TestCase):
    """k27 0060, round 2 (2026-12-09): the PMIC RTC is registered as ArmDTPlatform's board clock. The calendar at bsd_init is
    getGMTTimeOfDay(), which answered the version-string floor (build date as UTC less a day) because nothing registered a clock,
    so PEGetUTCTimeOfDay's "*secs == 0" hook never fired and piano_rtc_calendar() never ran."""

    PROTOTYPE = 'extern void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds));'

    @classmethod
    def setUpClass(cls):
        root = HERE.parents[1]
        cls.patch = next((root / 'patches' / 'k27').glob('0060-*.patch')).read_text()
        part = cls.patch.split('+++ b/osfmk/arm64/machine_routines.c\n', 1)[1].split('\ndiff --git ', 1)[0]
        cls.mr = part
        cls.added = '\n'.join(l[1:] for l in part.splitlines() if l.startswith('+'))

    def body(self, name):
        """The text of the function `name` (static int/void name(...) { ... }) in the added lines."""
        start = self.added.index(f'\n{name}(')
        end = self.added.index('\n}\n', start)
        return self.added[start:end + 3]

    def test_prototype_is_armdtplatforms(self):
        # ArmDTPlatform.cpp:62 (extern "C"): void armdt_platform_clock_register (int (*read) (uint64_t *seconds), void (*set) (uint64_t seconds))
        self.assertEqual(self.added.count(self.PROTOTYPE), 1)
        self.assertIn('static int\npiano_rtc_clock_read(uint64_t *seconds)', self.added)

    def test_registration_hook_and_gate(self):
        self.assertEqual(self.added.count('STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, piano_rtc_clock_init);'), 1)
        init = self.body('piano_rtc_clock_init')
        self.assertEqual(init.count('armdt_platform_clock_register(piano_rtc_clock_read, NULL);'), 1)   # read-only: no set function
        gate = init.index('PE_parse_boot_argn("piano-rtc"')
        self.assertIn('on != 1', init[gate:init.index('armdt_platform_clock_register')])
        self.assertIn('return;', init[gate:init.index('armdt_platform_clock_register')])
        # nothing else registers a clock, and nothing writes one back
        self.assertEqual(self.added.count('armdt_platform_clock_register('), 2)   # the prototype and the one call

    def test_reader_return_convention(self):
        rd = self.body('piano_rtc_clock_read')
        self.assertIn('piano_rtc_calendar(&utc) != 0', rd)
        self.assertIn('return -1;', rd)
        self.assertIn('return 0;', rd)
        # *seconds is written only after the date is known, and from the calendar's value
        self.assertLess(rd.index('piano_rtc_calendar(&utc)'), rd.index('*seconds = (uint64_t)utc;'))
        self.assertEqual(rd.count('*seconds ='), 1)

    def test_registration_path_does_not_depend_on_secs_zero(self):
        for name in ('piano_rtc_clock_read', 'piano_rtc_clock_init'):
            self.assertNotIn('== 0', self.body(name).replace('!= 0', ''), name)
            self.assertNotIn('*secs', self.body(name), name)
        # PEGetUTCTimeOfDay's hook stays (a platform that answers 0, e.g. without the floor), unchanged
        self.assertIn('if (*secs == 0 && piano_rtc_calendar(secs) == 0) {', self.patch)

    def test_first_piano_rtc_lines_come_from_the_readers_first_call(self):
        # piano_rtc_setup (the "RTC_RW APID ... offset ... from the SDAM cell" line) runs at the first piano_rtc_calendar call, and
        # the registered reader is that call's caller; the count line prints in the same first call; the ADT-floor line only once
        cal = self.added[self.added.index('\npiano_rtc_calendar(clock_sec_t *secs)'):]
        self.assertIn('piano_rtc_state = piano_rtc_setup() == 0 ? 1 : -1;', cal[:200])
        self.assertIn('if (!piano_rtc_logged) {', cal)
        self.assertIn('if (pick == 1 && !piano_rtc_floor_logged) {', cal)
        self.assertEqual(self.added.count('printf("piano-rtc: RTC_RW APID'), 1)
        self.assertEqual(self.added.count('the calendar starts there\\n"'), 1)

    def test_tail_anchor_of_later_patches_is_kept(self):
        # 0068 (and the series after it) anchor on "return 0; } #endif" at the end of this block: the new code sits before it
        tail = self.mr.split('+\tif (pick < 0) {', 1)[1]
        self.assertIn('+\t*secs = utc;\n+\treturn 0;\n+}\n #endif /* defined(XNU_VM_GUEST) */\n \n __attribute__((noreturn))', tail)

    def test_hunk_header_counts(self):
        import re
        for m in re.finditer(r'^@@ -\d+,(\d+) \+\d+,(\d+) @@[^\n]*\n(.*?)(?=^@@ |^diff --git |^-- $|\Z)', self.patch, re.M | re.S):
            body = m.group(3).split('\n')
            if body and body[-1] == '':
                body.pop()
            self.assertEqual(sum(1 for l in body if l[:1] in ' -'), int(m.group(1)))
            self.assertEqual(sum(1 for l in body if l[:1] in ' +'), int(m.group(2)))

    def test_floor_and_reader_semantics_against_the_measured_boots(self):
        k2 = 'Darwin Kernel Version 27.0.0: Wed Dec  9 01:24:21 +08 2026; leo:obj/DEVELOPMENT_ARM64_BCM2837'
        k3 = 'Darwin Kernel Version 27.0.0: Wed Dec  9 06:21:51 +08 2026; leo:obj/DEVELOPMENT_ARM64_BCM2837'
        self.assertEqual(version_floor(k2), 1796693061)   # the kern.boottime of all ten installed boots
        self.assertEqual(version_floor(k3), 1796710911)   # the K3 RAM boot
        built = version_floor(k2)
        real = 1796779461 + 3 * 3600   # a real date, 16+ h after the floor
        # nothing registered: the floor (the bug); registered and the RTC gives a date: count + cell; no answer: the floor
        self.assertEqual(board_clock_answer(built, None), built)
        self.assertEqual(board_clock_answer(built, lambda: (0, real)), real)
        self.assertEqual(board_clock_answer(built, lambda: (-1, 0)), built)           # reader: -1 when the RTC gives none
        self.assertEqual(board_clock_answer(built, lambda: (0, built - 1)), built)    # a stale cell: the floor's now >= built guard

    def test_prototype_matches_the_platform_source_when_present(self):
        import os
        src = Path(os.environ.get('PIANO_ARMDT_PLATFORM_SRC', 'ArmDTPlatform.cpp'))   # the platform library's source, when at hand
        if not src.is_file():
            self.skipTest('PIANO_ARMDT_PLATFORM_SRC is not set')
        text = src.read_text()
        self.assertIn('armdt_platform_clock_register (int (*read) (uint64_t *seconds), void (*set) (uint64_t seconds))', text)
        self.assertIn('if (read != nullptr && read (&now) == 0 && now >= built)', text)


class Stamps(unittest.TestCase):
    def test_lines_and_partials(self):
        out = io.StringIO()
        s = uc.Stamper(out)
        s.feed(b'PianoPower: rtc: 12', 100.0)
        s.feed(b'3 (x), enabled 1\r\nsecond\nthi', 101.25)
        s.feed(b'rd\n', 102.5)
        self.assertEqual(out.getvalue(), '101.250\tPianoPower: rtc: 123 (x), enabled 1\n101.250\tsecond\n102.500\tthird\n')
        self.assertEqual([g[1] for g in ro.parse(out.getvalue().splitlines())], [123])


class OpenPort(unittest.TestCase):
    """open_port must not flush: macOS raises DTR inside open(), the tablet's banner and log replay start at once, and
    tty.setraw's default TCSAFLUSH would throw away the first ~1 KB of every session (11-27 U3 analysis)."""

    def test_setraw_is_called_with_tcsanow(self):
        import os
        import pty
        import termios
        from unittest import mock
        master, slave = pty.openpty()
        try:
            with mock.patch.object(uc.tty, 'setraw', wraps=uc.tty.setraw) as setraw:
                fd = uc.open_port(os.ttyname(slave))
                os.close(fd)
            self.assertEqual(setraw.call_count, 1)
            args, kwargs = setraw.call_args
            when = args[1] if len(args) > 1 else kwargs.get('when')
            self.assertEqual(when, termios.TCSANOW)
        finally:
            os.close(master)
            os.close(slave)


if __name__ == '__main__':
    unittest.main()
