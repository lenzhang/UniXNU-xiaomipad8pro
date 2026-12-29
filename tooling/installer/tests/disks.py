# SPDX-License-Identifier: BSD-2-Clause-Patent
"""File-backed disks for the installer's tests: a factory GPT of this model in a sparse file, and the sgdisk of the installation
environment on it. The host's sgdisk reads an image file in 512-byte sectors, so this one works on the 4 KiB table itself;
test_layout.py has the real program take the same commands."""
from pathlib import Path
import struct
import sys
import uuid
import zlib

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE.parents[1] / 'persist')]
import test_sku_storage as stock  # noqa: E402

SECTOR, ENTRY = 4096, 128
BLOCKS = 124552192   # the 512 GB tablet's LUN 0 (tooling/persist/layout_pad2.py MEASURED)


def factory_disk(path, blocks=BLOCKS, seed='A'):
    head, tail = stock.synthetic_stock(blocks, seed)
    with open(path, 'wb') as disk:
        disk.truncate(blocks * SECTOR)
        disk.write(head)
        disk.seek((blocks - 6) * SECTOR)
        disk.write(tail)
    return Path(path)


def factory_disk_64(path, blocks=64167936, seed='A'):
    """A retail 64-entry factory GPT without 2-sector tail padding: last usable LBA = blocks - 4 (64167932 on 256 GB UFS)."""
    factory_disk(path, blocks=blocks, seed=seed)
    gpt = Gpt(path)
    gpt.last = blocks - 4
    raw = bytearray(gpt.entry(34))
    struct.pack_into('<Q', raw, 40, gpt.last)
    gpt.put(34, raw)
    gpt.save()
    return Path(path)


class Gpt:
    """The partition table of the disk image PATH, whole in both copies after every save()."""

    def __init__(self, path):
        self.path = Path(path)
        self.blocks = self.path.stat().st_size // SECTOR
        with self.path.open('rb') as disk:
            disk.seek(SECTOR)
            header = disk.read(SECTOR)
            self.count = struct.unpack_from('<I', header, 80)[0]
            disk.seek(struct.unpack_from('<Q', header, 72)[0] * SECTOR)
            self.entries = bytearray(disk.read(self.count * ENTRY))
        crc = struct.unpack_from('<I', header, 16)[0]
        assert crc == zlib.crc32(header[:16] + bytes(4) + header[20:92]), 'primary GPT header'
        assert struct.unpack_from('<I', header, 88)[0] == zlib.crc32(self.entries), 'primary GPT entries'
        self.guid = uuid.UUID(bytes_le=header[56:72])
        self.last = struct.unpack_from('<Q', header, 48)[0]

    def save(self):
        entries = bytes(self.entries)
        room = (-(-len(entries) // SECTOR)) * SECTOR

        def header(own, other, table):
            data = bytearray(SECTOR)
            struct.pack_into('<8sIIIIQQQQ', data, 0, b'EFI PART', 0x10000, 92, 0, 0, own, other, 6, self.last)
            data[56:72] = self.guid.bytes_le
            struct.pack_into('<QIII', data, 72, table, self.count, ENTRY, zlib.crc32(entries))
            struct.pack_into('<I', data, 16, zlib.crc32(data[:92]))
            return bytes(data)
        with self.path.open('r+b') as disk:
            for at, data in ((self.last + 1, entries.ljust(room, b'\0')), (self.blocks - 1, header(self.blocks - 1, 1, self.last + 1)),
                             (2, entries.ljust(room, b'\0')), (1, header(1, self.blocks - 1, 2))):
                disk.seek(at * SECTOR)
                disk.write(data)

    def entry(self, number):
        return self.entries[(number - 1) * ENTRY:number * ENTRY]

    def put(self, number, data):
        self.entries[(number - 1) * ENTRY:number * ENTRY] = data

    def parts(self):
        for number in range(1, self.count + 1):
            raw = bytes(self.entry(number))
            if any(raw[:16]):
                first, last, flags = struct.unpack_from('<QQQ', raw, 32)
                yield dict(number=number, first=first, last=last, flags=flags, name=raw[56:].decode('utf-16-le').rstrip('\0'),
                           kind=str(uuid.UUID(bytes_le=raw[:16])).upper(), guid=str(uuid.UUID(bytes_le=raw[16:32])).upper())

    def show(self):
        lines = [f'Disk /dev/disk/internal: {self.blocks} sectors, {self.blocks * SECTOR / 2**30:.1f} GiB',
                 f'Sector size (logical/physical): {SECTOR}/{SECTOR} bytes', f'Disk identifier (GUID): {str(self.guid).upper()}',
                 f'Partition table holds up to {self.count} entries', 'Main partition table begins at sector 2 and ends at sector 5',
                 f'First usable sector is 6, last usable sector is {self.last}', '',
                 'Number  Start (sector)    End (sector)  Size       Code  Name']
        return '\n'.join(lines + [f'{p["number"]:4}  {p["first"]:14}  {p["last"]:14}   1.0 GiB     8300  {p["name"]}'
                                  for p in self.parts()]) + '\n'

    def info(self, number):
        p = next(p for p in self.parts() if p['number'] == number)
        return (f'Partition GUID code: {p["kind"]} (Unknown)\nPartition unique GUID: {p["guid"]}\nFirst sector: {p["first"]}\n'
                f'Last sector: {p["last"]}\nAttribute flags: {p["flags"]:016X}\nPartition name: \'{p["name"]}\'\n')

    def sgdisk(self, *args):
        """Run the options of ARGS and write the table once, as sgdisk does."""
        changed = False
        for arg in args:
            name, _, value = arg.partition('=')
            fields = value.split(':')
            if name == '--set-alignment':
                continue
            number = int(fields[0])
            raw = bytearray(self.entry(number))
            if name == '--delete':
                raw = bytearray(ENTRY)
            elif name == '--new':
                assert not any(raw), f'entry {number} is in use'
                first, last = int(fields[1]), int(fields[2])
                assert 6 <= first <= last <= self.last and not any(p['first'] <= last and first <= p['last'] for p in self.parts())
                raw[16:32] = uuid.uuid4().bytes_le
                raw[:16] = uuid.UUID('0FC63DAF-8483-4772-8E79-3D69D8477DE4').bytes_le
                struct.pack_into('<QQQ', raw, 32, first, last, 0)
            elif name == '--typecode':
                raw[:16] = uuid.UUID(fields[1]).bytes_le
            elif name == '--change-name':
                raw[56:] = fields[1].encode('utf-16-le').ljust(72, b'\0')
            elif name == '--attributes':
                assert fields[1] == '='
                struct.pack_into('<Q', raw, 48, int(fields[2], 16))
            elif name == '--partition-guid':
                raw[16:32] = uuid.UUID(fields[1]).bytes_le
            else:
                raise AssertionError(f'sgdisk {arg}')
            self.put(number, raw)
            changed = True
        if changed:
            self.save()


def report(path):
    """What `installer-device inspect` prints of the disk's table."""
    table = Gpt(path)
    return table.show() + ''.join(table.info(p['number']) for p in table.parts())

