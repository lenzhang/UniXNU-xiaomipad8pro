# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build-support/tablet.py (the
# scratch filesystem). Changed: workspace_of() takes the store's first page, whose place the volume code knows.
"""Where an installation on the tablet keeps its downloads: a filesystem on the end of the macOS partition that the new system does not
reach while it is filled, or in free blocks beside an installed one. A later attempt on the same place for the same macOS build
mounts it again, so a failed installation does not download again."""
from contextlib import contextmanager
import ctypes
import errno
import fcntl
import json
import os
from pathlib import Path
import struct
import subprocess

PAGE, GIB = 4096, 1 << 30
# The pages the system disk fills before it takes the whole partition: macOS 27.3.1's (26C91) with the default account ends 22.2 GiB
# into the disk.
WORKSPACE = 40 * GIB
# The scratch filesystem: Apple's encrypted OS image (10.5 GiB; 10.6 in 26C5035r), the OS cryptex encrypted and plain (5.0 GiB), the
# rest of the Apple files and the prebuilt archives unpacked (under 1 GiB), the scan's outputs and the filesystem's own.
SCRATCH = 24 * GIB
BESIDE = 24 * GIB   # the new system disk beside an installed one: what macOS 27.3's fills, and room for APFS
MARKER = 'scratch.json'   # in the scratch filesystem: the geometry and macOS build it was made for
BLKZEROOUT = 0x127f
PUNCH_HOLE = 0x01 | 0x02   # FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE


def workspace_of(partition_bytes, first):
    """The pages from page FIRST of the partition, the store's first, to assemble in, which leave SCRATCH after them."""
    return min(WORKSPACE, partition_bytes - first * PAGE - SCRATCH) // PAGE


def zero(path, start, length):
    """Make [START, START + LENGTH) of the block device read as zeros: unmapped where the kernel can guarantee the zeros
    (write-zeroes with unmap), written with zeros otherwise (UFS: no WRITE SAME, so the kernel writes zero pages)."""
    fd = os.open(path, os.O_RDWR | os.O_CLOEXEC)
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_longlong, ctypes.c_longlong]
        if libc.fallocate(fd, PUNCH_HOLE, start, length) == 0:
            return 'unmap'
        if ctypes.get_errno() not in (errno.EOPNOTSUPP, errno.EINVAL):
            raise OSError(ctypes.get_errno(), f'{path}: fallocate')
        fcntl.ioctl(fd, BLKZEROOUT, struct.pack('<QQ', start, length))
        return 'write'
    finally:
        os.close(fd)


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
