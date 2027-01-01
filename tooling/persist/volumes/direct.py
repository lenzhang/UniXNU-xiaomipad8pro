# SPDX-License-Identifier: BSD-2-Clause-Patent
"""In-place Linux maintenance assembly. The caller owns exclusive access and verified member delivery."""
from contextlib import contextmanager
import errno
import fcntl
import json
import mmap
import os
from pathlib import Path
import struct
import subprocess
import tempfile

from . import apfs_vm, build_volumes, system_disk
from .system_disk import memory_check

PAGE, MIB, GIB = 4096, 1 << 20, 1 << 30
# The pages the system disk fills before finish(): macOS 27.3.1's (26C91) with the default account ends 22.2 GiB into the disk.
WORKSPACE = 40 * GIB
# The scratch filesystem: Apple's encrypted OS image (10.5 GiB), the OS cryptex encrypted and plain (5.0 GiB), the rest of the
# Apple files and the prebuilt archives unpacked (under 1 GiB), the scan's outputs and the filesystem's own.
SCRATCH = 24 * GIB
BESIDE = 24 * GIB   # the new system disk beside an installed one: what macOS 27.3's fills, and room for APFS
CHUNK = 128 * MIB   # an APFS chunk of 4 KiB blocks: the container grows by whole chunks
MARKER = 'scratch.json'   # in the scratch filesystem: the geometry and macOS build it was made for
BLKDISCARD, BLKZEROOUT = 0x1277, 0x127f
PIECE = 16 * MIB   # of zero()
# The kernel sends one ioctl's discards to the device all at once, each with 30 s (sd.c SD_TIMEOUT) to be answered in, the device's own
# queue included, and says nothing until the last is done. One GiB is at most a few commands.
DISCARD = GIB


def zero(path, start, length, progress=None):
    """Make [START, START + LENGTH) of the block device read as zeros, and return the bytes written for it. The range is discarded,
    DISCARD at a time: a UFS unit with thin provisioning type 3 reads zeros there from then on. That is not taken on trust (a type 2
    unit may keep the old data, and a device may take no discard): every PIECE is read, and zeros are written over one that holds
    anything else. PROGRESS(done, LENGTH) comes first and after each piece."""
    blank, written, discards = bytes(PIECE), 0, True
    if progress:
        progress(0, length)
    fd = os.open(path, os.O_RDWR | os.O_CLOEXEC | getattr(os, 'O_DIRECT', 0))
    try:
        with mmap.mmap(-1, PIECE) as pages, memoryview(pages) as view:   # O_DIRECT wants aligned memory
            for done in range(0, length, PIECE):
                at, size = start + done, min(PIECE, length - done)
                if discards and done % DISCARD == 0:
                    span = min(DISCARD, length - done)
                    try:
                        fcntl.ioctl(fd, BLKDISCARD, struct.pack('<QQ', at, span))
                    except OSError as error:
                        if error.errno != errno.EOPNOTSUPP:
                            raise OSError(error.errno, f'{path}: discard of {span} bytes at {at}: {error.strerror}') from error
                        discards = False
                try:
                    if os.preadv(fd, [view[:size]], at) != size:
                        raise OSError(errno.EIO, 'short read')
                    if pages[:size] != blank[:size]:
                        fcntl.ioctl(fd, BLKZEROOUT, struct.pack('<QQ', at, size))
                        written += size
                except OSError as error:
                    raise OSError(error.errno, f'{path}: {size} bytes at {at}: {error.strerror}') from error
                if progress:
                    progress(done + size, length)
    finally:
        os.close(fd)
    print(f'ZERO {path}: {length} bytes at {start} read as zeros, {written} of them written', flush=True)
    return written


def loop(path, offset, size, read_only=False):
    return subprocess.check_output(['losetup', '--find', '--show', *(['--read-only'] if read_only else []), '--offset',
                                    str(offset), '--sizelimit', str(size), str(path)], text=True).strip()


def detach(device):
    subprocess.run(['losetup', '--detach', device], check=False)


def mount_scratch(device, directory, key):
    """Mount the scratch filesystem DEVICE on DIRECTORY: the one a previous attempt made for KEY when it checks clean,
    a new one otherwise. Returns 'reused' or 'new'."""
    marker = Path(directory) / MARKER
    if subprocess.run(['e2fsck', '-p', device], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode in (0, 1) \
            and subprocess.run(['mount', '-t', 'ext4', device, directory], stderr=subprocess.DEVNULL).returncode == 0:
        try:
            if json.loads(marker.read_text()) == key:
                return 'reused'
        except (OSError, ValueError):
            pass
        subprocess.run(['umount', directory], check=True)
    subprocess.run(['mkfs.ext4', '-q', '-F', '-O', '^has_journal', '-E', 'nodiscard,lazy_itable_init=1', '-m', '0', device],
                   check=True)
    subprocess.run(['mount', '-t', 'ext4', device, directory], check=True)
    marker.write_text(json.dumps(key) + '\n')
    return 'new'


@contextmanager
def scratch_filesystem(partition, offset, size, directory, key):
    """The scratch filesystem on SIZE bytes of the partition from OFFSET, mounted on DIRECTORY: 'reused' or 'new' (mount_scratch,
    KEY and the place). What follows may write over it, so its marker goes with it; a failure keeps both."""
    directory.mkdir(parents=True, exist_ok=True)
    device = loop(partition, offset, size)
    try:
        state = mount_scratch(device, directory, dict(key, offset=offset, bytes=size))
        try:
            yield state
            (directory / MARKER).unlink()
            subprocess.run(['umount', directory], check=True)
        except BaseException:
            subprocess.run(['umount', '-l', directory], check=False)
            raise
    finally:
        detach(device)


def workspace_of(partition_bytes, pages):
    """The store's first page on the partition and the pages from it to assemble in, which leave SCRATCH after them."""
    first = 1 + system_disk.bitmap_blocks(pages)
    return first, min(WORKSPACE, partition_bytes - first * PAGE - SCRATCH) // PAGE


def store_commit(window, fd, prefix, extra):
    bitmap = bytearray(system_disk.bitmap_blocks(window.pages) * PAGE)
    bitmap[:prefix // 8] = b'\xff' * (prefix // 8)
    for page in [*range(prefix // 8 * 8, prefix), *extra]:
        bitmap[page >> 3] |= 1 << (page & 7)
    present = sum(b.bit_count() for b in bitmap)
    for block, data in ((1, bytes(bitmap)), (0, system_disk.store_header(window.pages, present, window.bound_lba))):   # the header last
        memory_check.written('store', fd, [(window.position(block, len(data)), data)])
    return present


def plain_members(images):
    """N12 already supplied plain members. Copy the OS once and leave both cryptexes as mount sources."""
    def put(directory, disk, offset, length):
        source = Path(images['OS'])
        if source.stat().st_size > length:
            raise ValueError('OS does not fit the main container')
        system_disk.copy_into(source, disk, offset)
        return dict(images, OS=None)
    return put


def make_system(disk, size, grown, directory, tools, members, recipe):
    """members writes verified OS directly at the main offset, returning paths of both plain cryptexes."""
    _, main = system_disk.geometry(size)
    images = members(directory, disk, main[0], grown or main[1])
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        return build_volumes.system(tools, Path(disk), size, images.get, recipe, tmp=Path(tmp), grown=grown)


def assemble(device, window, downloads, build, module, programs, members, recipe, prepare, clearing=None, fetch=lambda directory: None):
    """Fresh install. prepare scans the finished volumes and stages the matching boot set outside scratch. CLEARING: zero()'s progress.
    FETCH(the scratch directory) downloads: once, while all after it is done again where wrong data spoils it."""
    logical = window.pages * PAGE
    first, workspace = workspace_of(window.size, window.pages)
    _, main = system_disk.geometry(logical)
    grown = (workspace * PAGE - main[0]) // CHUNK * CHUNK
    if grown <= 0:
        raise ValueError('no main container space after reserving 24 GiB for downloads')
    tail = window.size - (first + workspace) * PAGE
    start = window.offset + first * PAGE
    with open(device, 'r+b', buffering=0) as dest:
        if dest.seek(0, os.SEEK_END) < window.offset + window.size:
            raise ValueError('partition shorter than the store window')
        window.write(dest.fileno(), 0, bytes(PAGE))
        os.fsync(dest.fileno())
        disk = loop(device, start, logical)
        try:
            with scratch_filesystem(device, start + workspace*PAGE, tail, Path(downloads), dict(macos=build)):
                tools = apfs_vm.Local(downloads, module, programs)
                fetch(Path(downloads))

                def make():
                    build_volumes.from_storage(disk)   # nothing of an attempt before may be written after this
                    zero(device, start, workspace * PAGE, clearing)
                    make_system(disk, logical, grown, Path(downloads), tools, members, recipe)
                memory_check.until_right('macOS', make)
            with tempfile.TemporaryDirectory() as folder:
                tools = apfs_vm.Local(folder, module, programs)
                written = system_disk.finish(disk, tools.mkapfs())
                final = system_disk.volumes(disk, tools.mkapfs())
                build_volumes.check(tools, disk, final)
                final.update(boot=build_volumes.boot_properties(final), store=vars(window))
                seed = Path(folder)/'scratch-disk.img'
                system_disk.empty_seed(seed, logical)
                prepare(tools, disk, final, seed)
        finally:
            detach(disk)
        store_commit(window, dest.fileno(), workspace, written)
    return final


def assemble_beside(device, window, downloads, build, module, programs, members, recipe, prepare, esp, progress=None,
                    clearing=None, fetch=lambda directory: None):
    """Reserve two runs in the current checkpoint. Release downloads before relocation and hold the source disk."""
    from .installation import resume
    with open(device, 'r+b', buffering=0) as dest:
        fd = dest.fileno()
        system = window.installed(fd)
        resume(esp, system)
        runs = system.set_aside([BESIDE, SCRATCH])
        if not runs:
            free = sorted((count * PAGE for _, count in system.free_runs()), reverse=True)
            raise ValueError(f'need free runs of {BESIDE} and {SCRATCH} bytes, {sum(free)} free, largest {free[:2]}')
        (first, blocks), (scratch, length) = runs
        offset, size = window.position(first, blocks*PAGE), blocks*PAGE
        key = dict(macos=build, checkpoint=system.xid)
        with scratch_filesystem(device, window.position(scratch, length*PAGE), length*PAGE, Path(downloads), key):
            fetch(Path(downloads))
            disk = loop(device, offset, size)
            try:
                tools = apfs_vm.Local(downloads, module, programs)

                def make():
                    build_volumes.from_storage(disk)   # nothing of an attempt before may be written after this
                    zero(device, offset, size, clearing)
                    return make_system(disk, size, None, Path(downloads), tools, members, recipe)
                record = memory_check.until_right('macOS', make)
                record.update(boot=build_volumes.boot_properties(record), store=vars(window))
                seed = Path(downloads)/'scratch-disk.img'
                system_disk.empty_seed(seed, window.pages * PAGE)
                files = prepare(tools, disk, record, seed)
            finally:
                detach(disk)
        plain = system_disk.PlainDisk(device, offset)
        try:
            return window.replace(fd, plain, record, esp, files, Path(programs)/'mkapfs', [runs[0]], progress)
        finally:
            plain.handle.close()
