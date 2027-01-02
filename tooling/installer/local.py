# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/transport.py (LocalSerial,
# LocalFastboot) and tools/installer/sparse.py (write).
# Changed: a file of its own; whole raw partition images instead of sparse ones; this board's bootloader arguments and disks.
"""The installer's own shell and the bootloader's partition commands, for the installer that runs on the tablet."""
import fcntl
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import subprocess

from layout import Refusal, note
import transfer  # noqa: F401 - puts the folder of the next one on the path
import memory_check

ABL_CMDLINE = '/run/piano/abl-cmdline'   # init keeps it: this kernel's own, or the copy the boot menu puts in the device tree
ESP_RO = '/run/piano/esp-ro'
ESP_SERIAL_RELS = ('EFI/UniXNU/Installer/backup/backup.json', 'EFI/UniXNU/Installer/state.json')
CHUNK = 4 << 20
BLKFLSBUF = 0x1261


def quote(value):
    return shlex.quote(str(value))


def kernel_name(name):
    """A partition's name as the kernel shows it (block/partitions/efi.c utf16_le_to_7bit): the low byte of each UTF-16 unit, '!' where its
    isprint() does not hold, up to the first 0."""
    low = name.encode('utf-16-le', 'surrogatepass')[::2].partition(b'\0')[0]
    return ''.join(chr(c) if 0x20 <= c <= 0x7E or c >= 0xA0 else '!' for c in low)


def read_uevent(place):
    """PLACE's uevent. Its PARTNAME can hold any byte from 0xA0 on, which is no UTF-8."""
    return (place / 'uevent').read_text(encoding='latin-1')


def cmdline_words(text):
    return dict(word.split('=', 1) for word in text.split() if '=' in word)


def write_image(path, device, status=None):
    """Write the partition image PATH to DEVICE from its start, and again what the disk does not give back. Returns its size."""
    size = Path(path).stat().st_size
    status = status or (lambda *args: None)
    with Path(path).open('rb') as image, open(device, 'r+b', buffering=0) as disk:
        if disk.seek(0, os.SEEK_END) < size:
            raise ValueError(f'{path} ({size} B) does not fit {device}')

        def write(places):
            status('write', 0, size, 'bytes')
            for at in places:
                data = os.pread(image.fileno(), CHUNK, at)
                if os.pwrite(disk.fileno(), data, at) != len(data):
                    raise OSError(f'short write to {device}')
                status('write', at + len(data), size, 'bytes')

        def wrong(places):
            os.fsync(disk.fileno())
            if stat.S_ISBLK(os.fstat(disk.fileno()).st_mode):
                fcntl.ioctl(disk, BLKFLSBUF)   # what is read back comes from the disk, not from this write
            status('verify', 0, size, 'bytes')
            found = []
            for at in places:
                data = os.pread(image.fileno(), CHUNK, at)
                if os.pread(disk.fileno(), len(data), at) != data:
                    found.append(at)
                status('verify', at + len(data), size, 'bytes')
            return found
        memory_check.converge(Path(device).name, list(range(0, size, CHUNK)), write, wrong)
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
            return self.serialno()
        if name.startswith('partition-size:'):
            return hex(int(self.sysfs(name.split(':', 1)[1]).joinpath('size').read_text()) * 512)
        raise RuntimeError('Missing fastboot variable ' + name)

    def _esp_serial(self, root):
        for rel in ESP_SERIAL_RELS:
            path = root / rel
            if not path.is_file():
                continue
            try:
                serial = json.loads(path.read_text()).get('serial')
            except (OSError, ValueError, TypeError, AttributeError):
                continue
            if isinstance(serial, str) and serial.strip() and not any(c.isspace() for c in serial.strip()):
                return serial.strip()
        return None

    def serialno(self):
        """The tablet's bootloader serial number: from ABL's arguments when present, else from the ESP's saved installer
        records, the device tree, or Qualcomm socinfo (when UEFI started the resident environment directly)."""
        cmdline = self.shell.path(ABL_CMDLINE)
        if cmdline.is_file():
            serial = cmdline_words(cmdline.read_text()).get('androidboot.serialno', '').strip()
            if serial:
                return serial
        for place in ('/run/setup-esp', '/'):
            if place == '/' and self.shell.root == Path('/'):
                continue
            serial = self._esp_serial(self.shell.path(place))
            if serial:
                return serial
        try:
            device = self.device('esp')
        except ValueError:
            device = None
        if device:
            mounted = False
            try:
                self.shell.run(f'mkdir -p {ESP_RO} && mount -t vfat -o ro {quote(device)} {ESP_RO}', quiet=True)
                mounted = True
                serial = self._esp_serial(self.shell.path(ESP_RO))
                if serial:
                    return serial
            except RuntimeError:
                pass
            finally:
                if mounted:
                    self.shell.run(f'umount {ESP_RO}', quiet=True)
                try:
                    self.shell.path(ESP_RO).rmdir()
                except OSError:
                    pass
        dt_serial = self.shell.path('/proc/device-tree/serial-number')
        if dt_serial.is_file():
            serial = dt_serial.read_text(errors='ignore').replace('\x00', '').strip()
            if serial and not any(c.isspace() for c in serial):
                return serial
        soc_serial = self.shell.path('/sys/devices/soc0/serial_number')
        if soc_serial.is_file():
            raw = soc_serial.read_text().strip()
            if raw:
                return format(int(raw, 0), '08x')
        raise RuntimeError('Missing fastboot variable serialno')

    def table_slots(self):
        """The slots whose boot partition has the A/B active attribute (bit 50) in its GPT entry."""
        active = []
        for slot in ('a', 'b'):
            uevent = self.sysfs('boot_' + slot).joinpath('uevent').read_text()
            node = re.search(r'^DEVNAME=(\S+)$', uevent, re.M)[1]
            number = re.search(r'^PARTN=(\d+)$', uevent, re.M)[1]
            info = self.shell.run(f'sgdisk -i {number} /dev/{re.sub(r"[0-9]+$", "", node)}')
            flags = re.search(r'Attribute flags: ([0-9A-Fa-f]{16})', info)
            if flags and int(flags[1], 16) >> 50 & 1:
                active.append(slot)
        return active

    def active_slot(self):
        """The one active slot of the table: the one ABL boots. The bootloader's arguments do not say it when the boot menu started this
        environment."""
        active = self.table_slots()
        if len(active) == 1:
            return active[0]
        # The table does not say it, or says both: the slot the bootloader started from, where it told the kernel.
        cmdline = self.shell.path(ABL_CMDLINE)
        started = cmdline_words(cmdline.read_text()).get('androidboot.slot_suffix', '') if cmdline.is_file() else ''
        note('active-slot', table='+'.join(active) or 'none', bootloader=started)
        if started in ('_a', '_b'):
            return started[1]
        raise Refusal(f'Active boot slots: {active or "none"}. 无法确认活动槽位（未写入任何数据）：请先正常启动一次澎湃 OS 进入桌面，再重新启动'
                      '安装器；仍然如此请提交反馈。请勿自行切换活动槽位。 / Which slot is active could not be confirmed (nothing was written): start '
                      'HyperOS normally once, then start the installer again; if it says the same, send the report. Do not switch slots yourself', 'active-slot', table='+'.join(active) or 'none')

    def sysfs(self, name):
        for uevent in sorted(self.shell.path('/sys/class/block').glob('*/uevent')):
            try:
                found = f'PARTNAME={name}\n' in read_uevent(uevent.parent) + '\n'
            except OSError:   # gone since the list was made: touch.py takes its mapping of Android's odm (dm-0) away in the same seconds
                continue
            if found:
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
