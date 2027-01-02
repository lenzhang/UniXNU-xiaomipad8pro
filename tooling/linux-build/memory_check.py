# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""A tablet whose memory or storage returns wrong data: what was written wrong is written again until it is right, the free memory is tested,
its bad pages taken out of use (W-523), and the DDR runs slower from then on (W-532).

setup_server.py begins a run; whoever finds wrong data calls suspect(). Nothing is tested where no run was begun (a tool on a computer) or
where no data was wrong. converge() is for what can be checked piece by piece, until_right() for a step that only works as a whole."""
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import ctypes
import hashlib
import io
import mmap
import os
import re
import shutil
import subprocess
import time

BLOCK, PAGE, LINE = 32 << 20, 4096, 64
SPARE = 3 << 29   # stays free for what else runs meanwhile
SECONDS = 12   # further pairs of patterns until then: a weak cell does not fail each time
MOST = 8192   # bad pages that are described and taken out of use, in ranges of which the log gets SHOWN
SHOWN = 32
# madvise(2) on Linux. Single pages come from the scattered free ones first, where the files were that read wrong; huge ones would leave
# just those untested. SOFT_OFFLINE (root): what the page holds moves to another one, and the kernel never hands the page out again.
NO_HUGE_PAGES, SOFT_OFFLINE = 15, 101
# In a row, that bring nothing forward: then it is given up, and never for the number of wrong pieces. A piece that fails every other time
# is wrong 20 times in a row once in a million; a step as a whole takes minutes, and fails less often.
ROUNDS, TRIES = 20, 6
# So many results of one step, all different, are not all wrong by chance: then it has something random in it, and the last one is taken.
ALIKE = 4
# MHz: gears of the DDR (ddr-freq-table in Xiaomi's device tree), from the top one down. Until every device of the tree has its driver, which
# here is never, Linux goes no lower than the vote which the bootloader left (icc-rpmh.c qcom_icc_get_bw): that need not be the top one.
GEARS = 4761, 4224, 3187, 2092
TABLE = 547, 1353, 1555, 1708, 2092, 2736, 3187, 3686, 4224, 4761   # the whole table: a mark that names none of them is ignored
SLOWER = '/sys/kernel/debug/qcom_aoss/ddr_frequency_mhz'   # asks the always-on processor for one fixed gear, until the next start
RUNNING = '/sys/kernel/debug/qcom_stats/ddr_stats'
# "ddr_freq=KHZ" in Android's partition mem names the gear which that very tablet must not use: Xiaomi's service ddr_freq writes it, the
# bootloader hands it on (/memory, dis_ddr_freq), and Android's qcom-dcvs takes the gear out of its table.
MARK = '/dev/disk/by-partlabel/mem'
# The LLCC's banks, and in each the count of ECC errors in its tags and in its data (llcc_v6_edac_reg_offset, *_ecc_error_status1).
BANKS, ERRORS = (0x24800000, 0x25800000, 0x24c00000, 0x25c00000), (0x47450, 0x820f8)
# What a wrong page table, pointer or instruction ends a program with, as the shell gives it: 128 and the signal (GitHub issue #56).
BROKEN = {132: 'SIGILL', 135: 'SIGBUS', 139: 'SIGSEGV'}
gear = GEARS[0]   # no faster one runs
settled = 0   # the gear that settle() went down to, in this run or in the one before that was not finished, 0: none
waiting = []   # how this run shows its test, until the test is made
doubtful = False   # data came out wrong in this run
crashed = False   # memory that went wrong ended the program before this one
repairing = None   # tells the user that something is done again


def begin(show, repair=lambda: None, earlier=''):
    """A new run. SHOW(test) calls TEST and tells the user meanwhile; REPAIR() tells them that something is done again. EARLIER: the text
    that a run which was not finished left of its SETTLED (tablet.py GEAR), '' without one."""
    global doubtful, repairing, settled
    waiting[:], doubtful, repairing = [show], crashed, repair
    left_out = marked()
    if left_out or earlier:
        measure()
    if left_out is not None:
        print(f'MEMORY DDR gear which Android leaves out on this tablet: {left_out or "none"}'
              f'{"" if left_out in (0, *TABLE) else ", which is no gear of this DDR: ignored"}', flush=True)
    if left_out == gear:
        slower(next(mhz for mhz in GEARS if mhz < gear))
    if earlier:
        mhz = int(earlier) if earlier.strip().isdecimal() else 0
        print(f'MEMORY DDR gear at which the test of an unfinished run settled: '
              f'{mhz if mhz in TABLE else f"{earlier!r}, which is no gear of this DDR: ignored"}', flush=True)
        if mhz in TABLE:
            settled = min(mhz, settled or mhz)
            if mhz < gear:
                slower(mhz)


def ended(code):
    """The installer ended with CODE and has started again. One of BROKEN is wrong data: the DDR runs a gear slower from now on, and each run is
    doubtful. At the slowest gear it stays there. Returns whether it runs slower now, None for any other code."""
    global crashed, settled
    if code not in BROKEN:
        return None
    crashed = True
    measure()
    print(f'MEMORY the installer was ended by {BROKEN[code]}, as by wrong data in memory, with the DDR at {gear} MHz', flush=True)
    less = next((mhz for mhz in GEARS if mhz < gear), 0)
    done = bool(less) and slower(less)
    print(f'MEMORY DDR asked for {gear} MHz from now on' if done else f'MEMORY no slower gear than {gear} MHz to go on with', flush=True)
    if gear < GEARS[0]:
        settled = gear
    return done


def suspect():
    """Data came out wrong. The first time in a run the free memory is tested, and the DDR runs slower; that never ends the run."""
    global doubtful
    try:
        show = waiting.pop()
    except IndexError:
        return
    doubtful = True
    try:
        show(settle)
    except Exception as error:
        print(f'MEMORY not tested: {type(error).__name__}: {error}', flush=True)


def forget_pages(fd=None):
    """What is read next, of the written file or disk FD too, comes from the storage, not from memory. FD's own pages are dropped, but on the
    tablet that is not enough: the filesystem is on a loop device, which reads the partition through a cache of its own (loop.c without
    direct I/O). Only the kernel's switch for all clean pages reaches that one (Linux, root)."""
    if fd is not None and hasattr(os, 'posix_fadvise'):
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    for value in '41':   # 4: no line in the kernel's log for each 1
        try:
            with open('/proc/sys/vm/drop_caches', 'w') as switch:
                switch.write(value)
        except OSError:
            return


def unreliable(name):
    """What the user is told once doing NAME again and again did not help."""
    return (f'这台平板的内存或存储不断返回错误的数据（{name}）：出错的部分已反复重做，仍然不对。已下载的都保留：点“重试”会接着修复，'
            f"不会重新下载。 / This tablet's memory or storage keeps returning wrong data ({name}): what was wrong was done again many times and "
            'is still not right. The downloads are kept: Try again goes on with the repair and does not download again')


def again(what):
    print(f'AGAIN {what}', flush=True)
    if doubtful:
        repairing()


def converge(name, todo, write, wrong):
    """WRITE(TODO), a list, and then again and again what WRONG(those just written) finds, read from the storage, until it finds none."""
    still = 0
    write(todo)
    while left := wrong(todo):
        suspect()
        still = still + 1 if len(left) == len(todo) else 0
        if still == ROUNDS:
            raise ValueError(unreliable(name))
        again(f'{name}: {len(left)} pieces read back wrong')
        todo = left
        write(todo)


def written(name, fd, pieces):
    """PIECES, [(byte offset, data)], on the disk FD, and again those which its storage does not give back."""
    def write(some):
        for at, data in some:
            if os.pwrite(fd, data, at) != len(data):
                raise OSError(f'{name}: short write at {at}')

    def wrong(some):
        os.fsync(fd)
        forget_pages(fd)
        return [piece for piece in some if os.pread(fd, len(piece[1]), piece[0]) != piece[1]]
    converge(name, list(pieces), write, wrong)


def copied(source, target):
    """SOURCE, a file or its bytes, as the file TARGET, on its storage."""
    def opened():
        return io.BytesIO(source) if isinstance(source, bytes) else open(source, 'rb')

    def write(_):
        with opened() as data, open(target, 'wb') as out:
            shutil.copyfileobj(data, out, 4 << 20)
            out.flush()
            os.fsync(out.fileno())

    def wrong(files):
        with opened() as data, open(target, 'rb') as out:
            if hasattr(os, 'posix_fadvise'):   # enough here, and the log is written this way all the time: no loop device lies under the ESP
                os.posix_fadvise(out.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
            same = hashlib.file_digest(data, 'sha256').digest() == hashlib.file_digest(out, 'sha256').digest()
        return [] if same else files
    converge(os.path.basename(target).removesuffix('.NEW'), [target], write, wrong)


def until_right(name, make, same=None, tries=TRIES):
    """MAKE(). Once data has come out wrong in this run, a MAKE that fails is made again. Where nothing would show that its result is wrong,
    SAME(result) says what must come out alike in two of them; otherwise the first one that does not fail is taken."""
    seen = []
    for left in reversed(range(tries)):
        try:
            result = make()
            mark = same(result) if same and doubtful else None
        except InterruptedError:
            raise
        except (Exception, SystemExit) as error:   # the APFS tools end with the latter
            if not doubtful:
                raise
            if not left:
                raise ValueError(unreliable(name)) from error
            again(f'{name}: {type(error).__name__}: {" ".join(str(error).split())[-200:]}')
            forget_pages()   # what it read may have been right on the storage
            continue
        if mark is None or mark in seen:
            return result
        seen.append(mark)
        if len(seen) > 1:
            again(f'{name}: came out in {len(seen)} ways')
        if len(seen) == ALIKE or not left:
            return result


def marked():
    """The gear in MHz that Android leaves out on this tablet, 0: none, None: not a tablet."""
    try:
        with open(MARK, 'rb') as text:
            found = re.search(rb'ddr_freq=(\d+)', text.read(PAGE))
    except OSError:
        return None
    return int(found[1]) // 1000 if found else 0


def slower(mhz):
    global gear
    try:
        with open(SLOWER, 'w') as order:
            order.write(str(mhz))
    except OSError as error:
        print(f'MEMORY DDR not set to {mhz} MHz: {error}', flush=True)
        return False
    gear = mhz
    return True


def settle():
    """TEST; then the DDR one gear slower, and again one while TEST finds wrong lines there too, and never a faster one again. Without one that
    is right it stays at the slowest, and SETTLED is that with the fewest."""
    global gear, settled
    before = ran()
    wrong = test()
    gear = running(before)
    found, least = {gear: wrong}, gear
    for mhz in [mhz for mhz in GEARS if mhz < gear]:
        if not slower(mhz):
            break
        found[mhz], least = test(), mhz
        if not found[mhz]:
            break
    else:
        least = min(found, key=found.get)
    if least < GEARS[0]:
        settled = least


def left_out():
    """What macOS must keep away from as well (docs/drivers/ddr-gears.md), in MHz, 0: nothing: the one gear of Android's mark, and the
    gear above which the test found the memory wrong."""
    mark = marked()
    return mark if mark in TABLE else 0, settled


def ran():
    """{MHz: seconds} at each gear of the DDR since the start, as the always-on processor counted them."""
    try:
        with open(RUNNING) as lines:
            return {int(mhz): int(ticks) / 19.2e6 for mhz, ticks in re.findall(r'DDR Freq (\d+)Mhz:.*Duration \(ticks\):(\d+)', lines.read())}
    except OSError:
        return {}


def running(before):
    """The gear at which the DDR ran most of the time since BEFORE, what ran() said then: GEAR is only what was asked for, or nothing was."""
    since = {mhz: seconds - before.get(mhz, 0) for mhz, seconds in ran().items()}
    return min(gear, max(since, key=since.get)) if any(since.values()) else gear


def measure():
    global gear
    before = ran()
    if before:
        time.sleep(1)
        gear = running(before)
        print(f'MEMORY DDR runs at {gear} MHz', flush=True)


def cache_errors():
    """The ECC errors which the banks of the last cache before the DDR have counted, in tags and in data, as in their registers. Another
    process reads them: a register that the firmware keeps to itself would end this one."""
    def read(place):
        done = subprocess.run(['/bin/busybox', 'devmem', hex(place), '32'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        return done.stdout.strip() if not done.returncode else f'({done.returncode})'
    try:
        return '; '.join(f'{name} {" ".join(read(bank + at) for bank in BANKS)}' for name, at in zip(('tags', 'data'), ERRORS))
    except OSError as error:
        return f'not read: {error}'


def available():
    """The bytes that can be taken without waiting for the storage. MemAvailable is free memory and nearly all pages of files
    (si_mem_available), but one that is not on the storage yet cannot be given up before it is there; and behind a loop device that write
    needs memory itself. With 1.9 GB of those the kernel killed the installer (GitHub issue #39)."""
    with open('/proc/meminfo') as lines:
        kib = {name: int(rest.split()[0]) for name, rest in (line.split(':') for line in lines)}
    return kib['MemAvailable'] - kib['Dirty'] - kib['Writeback'] << 10


def physical(address):
    with open('/proc/self/pagemap', 'rb', buffering=0) as pages:
        return (int.from_bytes(os.pread(pages.fileno(), 8, address // PAGE * 8), 'little') & (1 << 55) - 1) * PAGE


def test():
    """Patterns in pairs, the second the inverse of the first, each written everywhere before it is read. A block's pattern is one
    byte, another than its neighbour's, so that a write which went astray shows too. Returns how many wrong lines were read."""
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mmap.restype, libc.mmap.argtypes = ctypes.c_void_p, [ctypes.c_void_p, ctypes.c_size_t, *[ctypes.c_int] * 3, ctypes.c_long]
    libc.memset.argtypes, libc.memcmp.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_size_t], [ctypes.c_void_p] * 2 + [ctypes.c_size_t]
    libc.madvise.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
    libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    began, before, blocks, bad, once, lines, kinds = time.monotonic(), ran(), [], {}, [], [], []

    def value(block, turn):
        return ((block // BLOCK + turn // 2) * 37 ^ turn % 2 * 0xff) & 0xff

    def take(_):
        while available() > SPARE + os.cpu_count() * BLOCK:   # each of the others may be about to fill one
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
        old = value(block, turn - 1) if turn else 0   # new memory is all zeros
        good, found = bytes([right]) * PAGE, Counter()
        if ctypes.string_at(block, PAGE) == good and not libc.memcmp(block, block + PAGE, BLOCK - PAGE):
            return
        for page in range(block, block + BLOCK, PAGE):
            data = ctypes.string_at(page, PAGE)
            if data == good:
                continue
            fault = bad.setdefault(page, dict(block=block, turns=0, places=set(), ones=0, zeros=0)) if page in bad or len(bad) < MOST else None
            if fault:
                fault['turns'] += 1
            for start in range(0, PAGE, LINE):
                line = data[start:start + LINE]
                if line == good[:LINE]:
                    continue
                has = set(line)
                found['the old content' if has == {old} else 'another pattern' if len(has) == 1 else 'old and new content' if has == {old, right}
                      else 'something else'] += 1
                if fault:
                    lines.append((turn, page + start, line))
                    for at, byte in enumerate(line, start):
                        if byte != right:
                            fault['places'].add(at)
                            fault['ones'] |= byte & ~right
                            fault['zeros'] |= right & ~byte
        kinds.append(found)
        if not found:
            once.append(block)

    ranges, kept, turn, moved, where = [], set(), 0, 0, Counter()
    try:
        with ThreadPoolExecutor(os.cpu_count()) as pool:
            list(pool.map(take, range(os.cpu_count())))
            while turn < 2 or turn % 2 or time.monotonic() - began < SECONDS:
                if turn:
                    list(pool.map(fill, blocks, [turn] * len(blocks)))
                list(pool.map(check, blocks, [turn] * len(blocks)))
                # By now the caches have held other blocks: a line that is the same again is so in the DDR.
                moved += sum(ctypes.string_at(place, LINE) != line for when, place, line in lines if when == turn)
                turn += 1
        for place, page in sorted((physical(page), page) for page in bad):
            fault = bad[page]
            where[place >> 30] += 1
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
    seen = {mhz: seconds - before.get(mhz, 0) for mhz, seconds in ran().items()}
    kinds = sum(kinds, Counter())
    total, written = sum(kinds.values()) + len(once), len(blocks) * BLOCK * turn / 1e9
    print(f'MEMORY {len(blocks) * BLOCK >> 20} MiB of free memory tested with {turn} patterns in {time.monotonic() - began:.0f} s, DDR asked for '
          f'{gear} MHz and seen at {", ".join(f"{mhz} for {seconds:.0f} s" for mhz, seconds in seen.items() if seconds > .5) or "no gear"}: '
          f'{total} wrong lines of {LINE} bytes, {total / (written or 1):.2f} per GB written', flush=True)
    print(f'MEMORY ECC errors counted by the LLCC: {cache_errors()}', flush=True)
    if not total:
        return 0
    print(f'MEMORY the wrong lines held: {", ".join(f"{kind} {count}" for kind, count in kinds.most_common())}; {moved} came otherwise when read '
          f'again later, and {len(once)} more were right at once. {len(bad)} bad pages of 4 KiB in {len(ranges)} ranges, taken out of use '
          f'until the next start{f", in {len(kept)} places with the 32 MiB around them" if kept else ""}; pages in each GiB of addresses: '
          f'{", ".join(f"{gib}: {count}" for gib, count in where.items())}', flush=True)
    for last in ranges[:SHOWN]:
        print(f'MEMORY {last["start"]:#x} to {last["end"] - 1:#x}: {last["bytes"]} bytes in {last["lines"]} lines of 64, wrong in '
              f'{last["turns"]} patterns; bits that read 1 for 0: {last["ones"]:#04x}, 0 for 1: {last["zeros"]:#04x}', flush=True)
    return total
