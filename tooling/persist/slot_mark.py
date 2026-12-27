# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/boot_slot.py.
# Changed: the disk is any object with sector, read, write and flush, so that maint-session.py gives it LUN 4 through the
# maintenance image's shell; opening the disk on the tablet and saving on the ESP are left out. This tablet has boot_b on a LUN of
# its own (sdf13 beside sde13), so only boot_a's active bit is in the table read here.
"""Mark slot A as started successfully in the GPT that holds boot_a. A partition written directly keeps whatever mark it had, and
only Android sets it: without it ABL starts slot A 7 times and then stops in fastboot.

In both copies of the table this changes the eight A/B bits of boot_a's entry and the two CRCs over them, or nothing at all."""
from collections import namedtuple
from dataclasses import dataclass
import struct
import zlib

# UEFI 2.10, tables 5.5 and 5.6.
HEADER = struct.Struct('<8sIIIIQQQQ16sQIII')
Header = namedtuple('Header', 'signature revision size crc reserved lba other first last guid entries count entry_size '
                              'entries_crc')
ENTRY = struct.Struct('<16s16sQQQ72s')
Entry = namedtuple('Entry', 'kind guid first last attributes name')
# Byte 6 of the attributes, ABL's A/B bits (edk2 QcomModulePkg, PartitionTableUpdate.h): priority 48-49, active 50,
# retries left 51-53, successful 54, unbootable 55. MARKED is what fastboot flash leaves, 0x3F, and successful.
SLOT = 48 + 6
MARKED = 0x7F
ACTIVE = 1 << 50


def need(condition, message):
    if not condition:
        raise ValueError(message)


class Damaged(Exception):
    """A copy of the table does not read back as it was before."""


@dataclass(frozen=True)
class Copy:
    """One of the two copies of the table: the sector of its header and the sectors of its entries."""
    header: bytes
    entries: bytes

    @property
    def fields(self):
        return Header._make(HEADER.unpack_from(self.header))

    def runs(self):
        return (self.fields.entries, self.entries), (self.fields.lba, self.header)

    def find(self, name):
        """(number, entry) of the only partition called NAME."""
        size = self.fields.entry_size
        entries = [Entry._make(ENTRY.unpack_from(self.entries, i * size)) for i in range(self.fields.count)]
        found = [(number, e) for number, e in enumerate(entries, 1)
                 if e.name.decode('utf-16-le', 'replace').split('\0')[0] == name]
        need(len(found) == 1, f'the GPT has {len(found)} partitions named {name}')
        return found[0]

    def slot_offset(self, number):
        return (number - 1) * self.fields.entry_size + SLOT

    def with_slot(self, number, value):
        entries = bytearray(self.entries)
        entries[self.slot_offset(number)] = value
        header = bytearray(self.header)
        struct.pack_into('<I', header, 88, zlib.crc32(entries[:self.fields.count * self.fields.entry_size]))
        struct.pack_into('<I', header, 16, header_crc(header, self.fields.size))
        return Copy(bytes(header), bytes(entries))

    def others(self, number):
        """Every byte but the two CRCs and partition NUMBER's slot byte."""
        at = self.slot_offset(number)
        return (self.header[:16], self.header[20:88], self.header[92:], self.entries[:at], self.entries[at + 1:])


def header_crc(header, size):
    return zlib.crc32(header[:16] + bytes(4) + header[20:size])


def read_copy(disk, lba):
    """The copy whose header is at LBA, with both its CRCs checked."""
    header = disk.read(lba, 1)
    h = Header._make(HEADER.unpack_from(header))
    need(h.signature == b'EFI PART' and HEADER.size <= h.size <= disk.sector and h.crc == header_crc(header, h.size) and
         h.lba == lba and h.entry_size >= ENTRY.size, f'the GPT header at sector {lba} is damaged')
    size = h.count * h.entry_size
    entries = disk.read(h.entries, -(-size // disk.sector))
    need(h.entries_crc == zlib.crc32(entries[:size]), f'the GPT entries at sector {h.entries} are damaged')
    return Copy(header, entries)


def write_copy(disk, copy, number):
    """Write the two sectors of COPY that partition NUMBER's slot byte and the CRCs are in."""
    at = copy.slot_offset(number) // disk.sector
    disk.write(copy.fields.entries + at, copy.entries[at * disk.sector:(at + 1) * disk.sector])
    disk.write(copy.fields.lba, copy.header)
    disk.flush()


def put_back(disk, copies, number):
    for copy in copies:
        try:
            write_copy(disk, copy, number)
            same = read_copy(disk, copy.fields.lba) == copy
        except (OSError, ValueError):
            same = False
        if not same:
            raise Damaged(f'the partition table copy at sector {copy.fields.lba} could not be put back')


def mark(disk, boot_a, keep):
    """Mark BOOT_A, (number, first sector, last sector) as the kernel has it, in both copies of DISK's table, after
    KEEP(copies) has saved them. Returns whether anything was written. A ValueError leaves the table as it was."""
    primary = read_copy(disk, 1)
    backup = read_copy(disk, primary.fields.other)
    need(backup.fields.other == 1, 'the two GPT headers do not point at each other')
    need(backup.entries == primary.entries, 'the two copies of the GPT differ')
    sectors = [lba + i for copy in (backup, primary) for lba, data in copy.runs() for i in range(len(data) // disk.sector)]
    need(len(set(sectors)) == len(sectors), 'the two copies of the GPT overlap')
    number, entry = primary.find('boot_a')
    need((number, entry.first, entry.last) == boot_a, 'boot_a is elsewhere in the GPT than the kernel has it')
    need(entry.attributes & ACTIVE, 'slot A is not the active one')
    if primary.entries[primary.slot_offset(number)] == MARKED:
        return False
    keep((backup, primary))
    undo = []
    try:
        # One copy at a time, each read back before the other is touched; the first again once both are written.
        for copy, write in ((backup, True), (primary, True), (backup, False)):
            # The copy in doubt goes back first, while the other one is complete.
            undo = [copy] + [c for c in undo if c is not copy]
            if write:
                write_copy(disk, copy.with_slot(number, MARKED), number)
            now = read_copy(disk, copy.fields.lba)
            need(now.entries[now.slot_offset(number)] == MARKED and now.others(number) == copy.others(number),
                 f'the GPT copy at sector {copy.fields.lba} reads back differently')
    except Exception as error:
        put_back(disk, undo, number)
        raise ValueError(f'{error}; the partition table was put back as it was') from error
    return True
