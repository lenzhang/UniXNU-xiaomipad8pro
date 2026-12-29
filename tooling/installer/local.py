# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/transport.py (LocalSerial,
# LocalFastboot) and tools/installer/sparse.py (write).
# Changed: a file of its own; whole raw partition images instead of sparse ones; this board's bootloader arguments and disks.
"""The installer's own shell and the bootloader's partition commands, for the installer that runs on the tablet."""
import fcntl
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import subprocess

ABL_CMDLINE = '/run/piano/abl-cmdline'   # init keeps it: this kernel's own, or the copy the boot menu puts in the device tree
CHUNK = 4 << 20
BLKFLSBUF = 0x1261


def quote(value):
    return shlex.quote(str(value))


def cmdline_words(text):
    return dict(word.split('=', 1) for word in text.split() if '=' in word)


def write_image(path, device, status=None):
    """Write the partition image PATH to DEVICE from its start and read it back from the disk. Returns the bytes written."""
    size = Path(path).stat().st_size
    with Path(path).open('rb') as image, open(device, 'r+b', buffering=0) as disk:
        if disk.seek(0, os.SEEK_END) < size:
            raise ValueError(f'{path} ({size} B) does not fit {device}')
        disk.seek(0)
        if status:
            status('write', 0, size, 'bytes')
        while data := image.read(CHUNK):
            if disk.write(data) != len(data):
                raise OSError(f'short write to {device}')
            if status:
                status('write', image.tell(), size, 'bytes')
        os.fsync(disk.fileno())
        if stat.S_ISBLK(os.fstat(disk.fileno()).st_mode):
            fcntl.ioctl(disk, BLKFLSBUF)   # what is read back comes from the disk, not from this write
        image.seek(0)
        disk.seek(0)
        if status:
            status('verify', 0, size, 'bytes')
        while data := image.read(CHUNK):
            if disk.read(len(data)) != data:
                raise ValueError(f'{device} reads back differently')
            if status:
                status('verify', image.tell(), size, 'bytes')
    return size


class LocalSerial:
    """The installation environment's shell. ROOT prefixes the paths this side opens itself (tests give a scratch tree)."""

    def __init__(self, root='/'):
        self.root = Path(root)

    def path(self, name):
        return self.root / str(name).lstrip('/')

    def run(self, command, timeout=600, quiet=False):
        if not quiet:
            print('LOCAL ' + command, flush=True)
        result = subprocess.run(['sh', '-c', command], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
        text = result.stdout.decode(errors='replace')
        if result.returncode:
            raise RuntimeError(text)
        return text.strip()

    def download(self, remote, local):
        print(f'LOCAL copy {remote} -> {local}', flush=True)
        with self.path(remote).open('rb') as src, Path(local).open('xb') as dst:
            shutil.copyfileobj(src, dst, CHUNK)
            dst.flush()
            os.fsync(dst.fileno())


class LocalFastboot:
    """Fastboot's partition commands done by the installer on the tablet: flash writes the partition and reads it back, erase
    discards it as the bootloader's erase unmaps it, and the variables come from ABL's identity arguments. Partitions are found by
    name in sysfs, which follows the table the kernel has read last."""

    def __init__(self, shell, disk, status=None):
        self.status = status
        self.shell = shell
        self.disk = disk

    def variable(self, name):
        if name == 'current-slot':
            return self.active_slot()
        if name == 'serialno':
            return cmdline_words(self.shell.path(ABL_CMDLINE).read_text())['androidboot.serialno']
        if name.startswith('partition-size:'):
            return hex(int(self.sysfs(name.split(':', 1)[1]).joinpath('size').read_text()) * 512)
        raise RuntimeError('Missing fastboot variable ' + name)

    def active_slot(self):
        """The slot whose boot partition has the A/B active attribute (bit 50) in its GPT entry: the one ABL boots. The
        bootloader's arguments do not say it when the boot menu started this environment."""
        active = []
        for slot in ('a', 'b'):
            uevent = self.sysfs('boot_' + slot).joinpath('uevent').read_text()
            node = re.search(r'^DEVNAME=(\S+)$', uevent, re.M)[1]
            number = re.search(r'^PARTN=(\d+)$', uevent, re.M)[1]
            info = self.shell.run(f'sgdisk -i {number} /dev/{re.sub(r"[0-9]+$", "", node)}')
            if int(re.search(r'Attribute flags: ([0-9A-Fa-f]{16})', info)[1], 16) >> 50 & 1:
                active.append(slot)
        if len(active) != 1:
            raise RuntimeError(f'Active boot slots: {active or "none"}')
        return active[0]

    def sysfs(self, name):
        for uevent in sorted(self.shell.path('/sys/class/block').glob('*/uevent')):
            if f'PARTNAME={name}\n' in uevent.read_text() + '\n':
                return uevent.parent
        raise ValueError(f'No partition named {name}')

    def device(self, name):
        node = re.search(r'^DEVNAME=(\S+)$', self.sysfs(name).joinpath('uevent').read_text(), re.M)[1]
        return '/dev/' + node

    def writable(self, name):
        """Lift the read-only bit init gives every disk from the one NAME is on, and from the partition, which has its own."""
        device = self.device(name)
        self.shell.run(f'blockdev --setrw {re.sub(r"[0-9]+$", "", device)} && blockdev --setrw {device}')
        return device

    def erase(self, name):
        self.shell.run('blkdiscard ' + quote(self.writable(name)))

    def flash(self, name, path):
        device = self.writable(name)
        print(f'LOCAL flash {name} ({device}): {write_image(path, self.shell.path(device), self.status)} bytes written and read back', flush=True)
