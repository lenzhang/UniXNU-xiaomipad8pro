#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/layout.py, itself from
# https://github.com/yzddmr6/onepluspad-2pro-mainline 0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf, tools/prepare-dualboot.py (adapted).
# Changed: this tablet's table, partition names and default sizes (layout_pad2.py); macOS between the ESP and Linux, Shared a part of its
# own; macos_nvram last, in the tail every Piano table leaves free, so that an installed table takes it without moving a partition;
# entries out of disk order are read; the two raw copies of the table are read and rendered here, since the computer writes them.
"""Read LUN 0's partition table and plan the layouts of this tablet: Android, macOS and Linux in the sizes the user gives, macOS taking
what the others leave. No device IO.

  layout_plan.py --head HEAD.bin --tail TAIL.bin [--layout L] [--android-gib N] [--linux-gib N] [--shared-gib N]

shows a tablet's own table, and with --layout the one planned over it, its data store and what macOS gets."""
import argparse
import json
import re
import struct
import sys
import uuid
import zlib
from dataclasses import dataclass, replace
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import layout_pad2 as pad  # noqa: E402

SECTOR = 4096
MIB = 1024 ** 2
GIB = 1024 ** 3
ALIGN = pad.ALIGN
DISK = '/dev/disk/internal'   # the installation environment links it to LUN 0
ESP_LABEL = 'PIANOESP'        # build-esp.py LABEL
ESP_NAME, NVRAM_NAME, MACOS_NAME = 'esp', pad.NVRAM_NAME, 'macos_data'
LINUX_NAME, SHARED_NAME = 'linux_rootfs', 'shared_data'
LEGACY_LINUX = 'linux_data'   # of the layouts before the single pool; an installation replaces it with everything else
NVRAM_BLOCKS = pad.NVRAM_BLOCKS
# The systems of each layout, in the order of the boot menu.
LAYOUT_SYSTEMS = {'macos': ('macos',), 'android-macos': ('macos', 'android'), 'linux-macos': ('macos', 'linux'),
                  'android-linux-macos': ('macos', 'linux', 'android')}
LAYOUTS = tuple(LAYOUT_SYSTEMS)
PARTITIONS = {'android': ('userdata',), 'linux': (LINUX_NAME, LEGACY_LINUX), 'shared': (SHARED_NAME,), 'macos': (MACOS_NAME,)}
# The least each can be given: layout_pad2's floors, and for macOS the donor's (the system with its cryptexes takes about 30 GiB).
LEAST_GIB = {'android': pad.USERDATA_GIB_MIN, 'linux': pad.MIN_ROOT_BLOCKS // pad.GIB, 'shared': 1, 'macos': 64}
SHARED_GIB = 4                # Shared without Linux: two update packages of about 1 GiB (tooling/update), and room for files
TYPES = {'userdata': pad.USERDATA_TYPE, ESP_NAME: pad.ESP_TYPE, MACOS_NAME: pad.MACOS_DATA_TYPE, LINUX_NAME: pad.LINUX_TYPE,
         LEGACY_LINUX: pad.LINUX_TYPE, SHARED_NAME: pad.SHARED_TYPE, NVRAM_NAME: pad.NVRAM_TYPE}

# Entries 1-33 of LUN 0 as every unit of the model leaves the factory (test_sku_storage.py STOCK): name, last block, type GUID. Each
# starts after the one before, the first at block 6. No layout moves them.
PROTECTED = (
    ('switch', 7, '6A4AFEF7-0D3F-453A-8A48-6373F67FFFF0'), ('ssd', 15, '2C86E742-745E-4FDD-BFD8-B6A7AC638772'),
    ('dbg', 23, '7B00B63B-DB10-4A44-B544-14D344F55DAC'), ('bk01', 31, '60CC1090-1FF1-4329-9FBA-7AA104F27F2B'),
    ('secinfo', 63, 'A2C69630-8BB1-4A8C-9D9F-38AB1D15C06C'), ('bk03', 127, '53E5B8DE-C6A6-4767-875F-6B72ECBED0B0'),
    ('bk04', 255, '30AEBF41-C0DB-4F61-B467-C454EFBE20C4'), ('keystore', 383, 'DE7D4029-0F5B-41C8-AE7E-F6C023A02B33'),
    ('frp', 511, '91B72D4D-71E0-4CBF-9B8E-236381CFF17A'), ('countrycode_a', 767, 'AE74A94E-A7D5-4A73-87C7-2A624E5C2733'),
    ('countrycode_b', 1023, 'A2B8E08C-9071-459E-8CE1-12D875CA2F20'), ('misc', 2047, '82ACC91F-357C-4A68-9C8F-689E1B1A23A1'),
    ('bk05', 4095, '148A567D-D92F-4E05-B2D0-D425171C07DB'), ('logfs', 6143, 'BC0330EB-3410-4951-A617-03898DBE3372'),
    ('ffu', 8191, '7C7E2B25-D52C-4829-BA6E-76408DF1B3CF'), ('vm-persist', 17919, '15F54A44-CB65-4CC5-92DE-38B13485BFDF'),
    ('vm-bootsys_a', 23039, '7B034C58-8AFC-4974-9444-B03FBEE85236'), ('vm-bootsys_b', 28159, '77036CD4-03D5-42BB-8ED1-37E5A88BAA34'),
    ('mbnconfig', 36351, 'D96AA8FC-3B97-D9E6-1447-95A39CA79EC3'), ('metadata', 52735, '988A98C9-2910-4123-AAEC-1CF6B1BC28F9'),
    ('devinfo', 52737, '65ADDCF4-0C5C-4D9A-AC2D-D90B5CBFCD03'), ('vbmeta_system_a', 52769, '1344859D-3A6A-4C14-A316-9E696B3A5400'),
    ('vbmeta_system_b', 52801, 'FE3AB853-5B66-4D4A-BF85-8D90AF1C2C4A'), ('bk07', 54015, '18E5CA2F-A642-48B8-82D3-96E444258252'),
    ('charger', 54271, 'DEFDB200-D1CB-ACF2-2CE0-A112423B87D3'), ('blackbox', 96255, '048E9437-3C11-4ED5-A9C1-2C3F42E1383A'),
    ('oops', 100351, 'C549751F-0A51-4334-A85E-7D3F4FDB3127'), ('rawdump', 177151, '66C9B323-F7FC-48B6-BF96-6F32E335A428'),
    ('opconfig', 182271, '6690B4CE-70E9-4817-B9F1-25D64D888357'), ('mem', 183295, '421884ED-C87B-4E42-8A93-DBA45EFF4F5C'),
    ('mtdblk', 191487, '765D015E-F055-4F21-A741-74914A7A924D'), ('rescue', 224255, '5594C694-C871-4B5F-90B1-690A6F68E0F7'),
    ('super', 3632127, '89A12DE1-5E41-4CB3-8B4C-B1441EB5DA38'),
)
KEPT = len(PROTECTED)         # the entries before userdata
# The other type a protected partition has on some tablets (tooling/installer/board.py ALSO): bk07's place and size are the same.
ALSO = {'bk07': '18E5CA2F-A642-488B-82D3-96E444258252'}


def need(condition, message):
    if not condition:
        raise ValueError(message)


@dataclass(frozen=True)
class Partition:
    number: int
    first: int
    last: int
    name: str
    kind: str
    guid: str
    flags: str = '0000000000000000'

    @property
    def blocks(self):
        return self.last - self.first + 1

    @property
    def size(self):
        return self.blocks * SECTOR


@dataclass
class Table:
    sectors: int
    last: int
    guid: str
    parts: list

    def part(self, name):
        found = [p for p in self.parts if p.name == name]
        need(len(found) == 1, f'Expected exactly one {name} partition')
        return found[0]

    def has(self, name):
        return any(p.name == name and p.kind == TYPES[name] for p in self.parts)


def geometry(sectors, sector, last):
    return f'{sectors} sectors of {sector} bytes, the last usable one {last}'


def parse(text):
    """Accept sgdisk's print and info records."""
    def field(pattern, source=text):
        match = re.search(pattern, source, re.M)
        need(match is not None, f'Missing sgdisk field: {pattern}')
        return match[1]
    sectors = int(field(r'Disk \S+: (\d+) sectors'))
    sector = int(field(r'Sector size \(logical/physical\): (\d+)/'))
    last = int(field(r'last usable sector is (\d+)'))
    need(sector == SECTOR, f'Expected {SECTOR}-byte logical sectors; the disk has {geometry(sectors, sector, last)}')
    guid = field(r'Disk identifier \(GUID\): ([A-Fa-f0-9-]+)').upper()
    rows = re.findall(r'^\s*(\d+)\s+(\d+)\s+(\d+)\s+.*?\s+[0-9A-Fa-f]{4}\s+(\S+)\s*$', text, re.M)
    infos = {}
    for match in re.finditer(r'Partition GUID code: ([\s\S]*?)(?=Partition GUID code:|\Z)', text):
        info = 'Partition GUID code: ' + match[1]
        name = field(r"Partition name: '([^']+)'", info)
        infos[name] = (field(r'Partition GUID code: ([A-Fa-f0-9-]+)', info).upper(),
                       field(r'Partition unique GUID: ([A-Fa-f0-9-]+)', info).upper(),
                       field(r'Attribute flags: ([A-Fa-f0-9]+)', info))
    parts = []
    for n, start, end, name in rows:
        need(name in infos, f'Missing partition identity for {name}')
        parts.append(Partition(int(n), int(start), int(end), name, *infos[name]))
    return Table(sectors, last, guid, parts)


# The two raw copies, as the computer saves and writes them: HEAD is LBA 0-5 (protective MBR, header, entries), TAIL the last 5 LBAs
# (entries, header). A 6-block tail bin of backup-partitions.sh starts one block earlier, in userdata; that block is left alone.

HEADER = struct.Struct('<8sIIIIQQQQ16sQIII')
ENTRY = struct.Struct('<16s16sQQQ72s')
COUNT = pad.ENTRY_COUNT


def _guid(raw):
    return str(uuid.UUID(bytes_le=bytes(raw))).upper()


def read_either(head, tail):
    """The table of a disk one of whose copies a cut write may have damaged or left behind: the primary's, else the backup's."""
    blank = bytes(SECTOR)
    for source in ('primary', 'backup'):
        # A copy describes itself; the other one is made from it.
        if source == 'primary':
            other = bytearray(tail[-5 * SECTOR:])
            fields = bytearray(head[SECTOR:2 * SECTOR])
            other[:4 * SECTOR] = head[2 * SECTOR:6 * SECTOR]
            struct.pack_into('<QQ', fields, 24, *struct.unpack_from('<QQ', fields, 24)[::-1])
            struct.pack_into('<Q', fields, 72, (struct.unpack_from('<Q', fields, 24)[0] - 4) % (1 << 64))     # a wiped header says 0
            other[4 * SECTOR:] = _sealed(fields)
            pair = head, bytes(other)
        else:
            fields = bytearray(tail[-SECTOR:])
            struct.pack_into('<QQ', fields, 24, *struct.unpack_from('<QQ', fields, 24)[::-1])
            struct.pack_into('<Q', fields, 72, 2)
            pair = blank + _sealed(fields) + tail[-5 * SECTOR:-SECTOR], tail
        try:
            return read_gpt(*pair)
        except ValueError as error:
            problem = error
    raise ValueError(f'both copies of the GPT are damaged ({problem})')


def _copy(block, blob, lba, other, entries_lba):
    """(fields the two copies share, the entries) of one copy whose header is BLOCK, both CRCs and its place on the disk checked."""
    signature, revision, size, crc, reserved, at, alternate, first, last, guid, entries, count, entry, entries_crc = HEADER.unpack_from(block)
    need((signature, revision, size, reserved) == (b'EFI PART', 0x10000, HEADER.size, 0) and
         zlib.crc32(block[:16] + bytes(4) + block[20:size]) == crc, f'the GPT header at sector {lba} is damaged')
    need((at, alternate, entries, count, entry) == (lba, other, entries_lba, COUNT, ENTRY.size),
         f'the GPT header at sector {lba} describes another disk')
    need(zlib.crc32(blob) == entries_crc, f'the GPT entries at sector {entries_lba} are damaged')
    return (first, last, guid), blob


def _sealed(header):
    header = bytearray(header)
    struct.pack_into('<I', header, 16, 0)
    struct.pack_into('<I', header, 16, zlib.crc32(header[:HEADER.size]))
    return bytes(header)


def read_gpt(head, tail):
    """The table the two raw copies hold; a ValueError when either is damaged or they differ."""
    tail = tail[-5 * SECTOR:]
    need(len(head) == 6 * SECTOR and len(tail) == 5 * SECTOR, 'a saved GPT copy is short')
    size, last_lba = COUNT * ENTRY.size, struct.unpack_from('<Q', head, SECTOR + 32)[0]
    primary = _copy(head[SECTOR:2 * SECTOR], head[2 * SECTOR:2 * SECTOR + size], 1, last_lba, 2)
    backup = _copy(tail[4 * SECTOR:], tail[:size], last_lba, 1, last_lba - 4)
    need(primary == backup, 'the two copies of the GPT differ')
    (first, last, guid), blob = primary
    need(first == 6, f'unexpected first usable sector {first}')
    parts = []
    for i in range(COUNT):
        kind, unique, start, end, flags, name = ENTRY.unpack_from(blob, i * ENTRY.size)
        if any(kind):
            parts.append(Partition(i + 1, start, end, name.decode('utf-16-le').rstrip('\0'), _guid(kind), _guid(unique), f'{flags:016X}'))
    return Table(last_lba + 1, last, _guid(guid), parts)


def render(table, head, tail):
    """(HEAD, TAIL) with TABLE in both copies: the entries that differ from what they hold and the CRCs over them, no other byte."""
    old = {p.number: p for p in read_gpt(head, tail).parts}
    new = {p.number: p for p in table.parts}
    blob = bytearray(head[2 * SECTOR:2 * SECTOR + COUNT * ENTRY.size])
    for number in sorted(old.keys() | new.keys()):
        p, at = new.get(number), (number - 1) * ENTRY.size
        need(number <= COUNT, f'the GPT holds {COUNT} partitions')
        if p != old.get(number):
            blob[at:at + ENTRY.size] = ENTRY.pack(uuid.UUID(p.kind).bytes_le, uuid.UUID(p.guid).bytes_le, p.first, p.last,
                                                  int(p.flags, 16), p.name.encode('utf-16-le')) if p else bytes(ENTRY.size)

    def copy(data, header, entries):
        data = bytearray(data)
        data[entries:entries + len(blob)] = blob
        struct.pack_into('<I', data, header + 88, zlib.crc32(blob))
        struct.pack_into('<I', data, header + 16, 0)
        struct.pack_into('<I', data, header + 16, zlib.crc32(data[header:header + HEADER.size]))
        return bytes(data)
    end = len(tail)
    head, tail = copy(head, SECTOR, 2 * SECTOR), copy(tail, end - SECTOR, end - 5 * SECTOR)
    need(read_gpt(head, tail) == table, 'the rendered GPT does not read back as planned')
    return head, tail


def _prefix_differs(parts):
    """The number of the first partition that differs from the factory's 33, None when none does. The two partitions of an A/B
    pair may carry their type GUIDs in either order."""
    want, first = [], 6
    for number, (name, last, kind) in enumerate(PROTECTED, 1):
        if number <= len(parts) and parts[number - 1].name == name and parts[number - 1].kind == ALSO.get(name):
            kind = ALSO[name]
        want.append((number, name, first, last, kind))
        first = last + 1
    have = [(p.number, p.name, p.first, p.last, p.kind) for p in parts[:KEPT]]
    for i in range(len(want) - 1):
        a, b = want[i], want[i + 1]
        if a[1].endswith('_a') and b[1] == a[1][:-2] + '_b' and [h[4] for h in have[i:i + 2]] == [b[4], a[4]]:
            want[i], want[i + 1] = (*a[:4], b[4]), (*b[:4], a[4])
    return next((w[0] for i, w in enumerate(want) if i >= len(have) or have[i] != w), None)


def validate(table):
    """The kind of layout TABLE has: stock, linux, macos or linux-macos. Its partitions may have been resized since plan() made
    them, or be an earlier Piano layout: sizes, alignment and order are plan()'s, not asked here."""
    need(pad.capacity_of(table.sectors) and table.last == table.sectors - 6,
         'Only this tablet\'s UFS disk geometries are accepted; the disk has ' + geometry(table.sectors, SECTOR, table.last))
    need(len(table.parts) > KEPT, 'Missing userdata')
    need(len({p.name for p in table.parts}) == len(table.parts), 'Duplicate partition names')
    differs = _prefix_differs(table.parts)
    need(differs is None, f'Protected partition {differs} differs from the supported layout; nothing was written')
    data = table.parts[KEPT]
    need((data.number, data.name, data.first, data.kind) == (KEPT + 1, 'userdata', pad.USERDATA_FIRST, TYPES['userdata']),
         'userdata identity or start differs')
    placed = sorted(table.parts, key=lambda p: p.first)
    for a, b in zip(placed, placed[1:]):
        need(a.first <= a.last < b.first, 'Overlapping partitions')
    need(placed[-1].first <= placed[-1].last, 'Overlapping partitions')
    need(placed[-1].last <= table.last, 'Partition exceeds the disk')
    tail = table.parts[KEPT + 1:]
    for part in tail:
        need(part.name in TYPES, f'Unrecognized partition {part.name}')
        need(part.kind == TYPES[part.name], f'Wrong type for {part.name}')
    names = {p.name for p in tail}
    need(MACOS_NAME not in names or ESP_NAME in names, 'macos_data without an esp')
    kind = [system for system, name in (('linux', LINUX_NAME), ('macos', MACOS_NAME)) if name in names]
    return '-'.join(kind) or 'stock'


def default_gib(table, layout):
    """What each system but macOS gets unless told otherwise: layout_pad2.py's default policy for this disk."""
    systems = LAYOUT_SYSTEMS[layout]
    spec = pad.default_spec(table.sectors, policy=pad.POLICY_TRIPLE_OS if 'linux' in systems else pad.POLICY_FULL_DISK_MACOS)
    sizes = dict(android=spec['userdata_gib'] if 'android' in systems else LEAST_GIB['android'], shared=SHARED_GIB)
    if 'linux' in systems:
        entries = {e['name']: e['blocks'] for e in pad.triple_os(spec)['entries']}
        sizes.update(linux=spec['linux_rootfs_gib'], shared=entries[SHARED_NAME] // pad.GIB)
    return sizes


def _made(table, number, first, blocks, name):
    return Partition(number, first, first + blocks - 1, name, TYPES[name], str(pad.unique_guid(table.guid, name, number)).upper())


def with_nvram(table):
    """TABLE with the boot guard's macos_nvram, after everything else on the disk; unchanged when it has one or nothing free there."""
    first = pad.align8(max(p.last for p in table.parts) + 1)
    if table.has(NVRAM_NAME) or first + NVRAM_BLOCKS - 1 > table.last:
        return table
    return replace(table, parts=table.parts + [_made(table, table.parts[-1].number + 1, first, NVRAM_BLOCKS, NVRAM_NAME)])


def plan(table, layout, sizes=None):
    """The table of LAYOUT on this disk, with SIZES, the GiB of its systems where they are not the default. macOS gets the rest."""
    validate(table)
    need(layout in LAYOUT_SYSTEMS, 'Unknown requested layout')
    wanted, sizes = default_gib(table, layout), dict(sizes or {})
    need(sizes.keys() <= wanted.keys(), f'Layout {layout} has no size for {", ".join(sorted(sizes.keys() - wanted.keys()))}')
    wanted.update(sizes)
    for system, gib in wanted.items():
        need(type(gib) is int and gib >= LEAST_GIB[system], f'{system} needs at least {LEAST_GIB[system]} GiB')
    user = replace(table.parts[KEPT], last=pad.USERDATA_FIRST + wanted['android'] * pad.GIB - 1)
    esp_first = pad.align8(user.last + 1)
    macos_first = esp_first + pad.ESP_BLOCKS
    after = sum(wanted.get(system, 0) for system in ('linux', 'shared')) * pad.GIB
    end = (table.last + 1 - pad.TAIL_MIN) // ALIGN * ALIGN   # what the reserved tail leaves, on the partition grid
    macos_blocks = end - after - macos_first
    need(macos_blocks >= LEAST_GIB['macos'] * pad.GIB,
         f'macOS needs at least {LEAST_GIB["macos"]} GiB; these sizes leave it {max(0, macos_blocks) // pad.GIB}')
    parts = table.parts[:KEPT] + [user]
    cursor = esp_first
    for name, blocks in ((ESP_NAME, pad.ESP_BLOCKS), (MACOS_NAME, macos_blocks), (LINUX_NAME, wanted.get('linux', 0) * pad.GIB),
                         (SHARED_NAME, wanted.get('shared', 0) * pad.GIB)):
        if blocks:
            parts.append(_made(table, len(parts) + 1, cursor, blocks, name))
            cursor += blocks
    return with_nvram(replace(table, parts=parts))


def shares(table, layout):
    """The whole GiB each part of LAYOUT has in TABLE, macOS last."""
    systems = (*LAYOUT_SYSTEMS[layout], 'shared')
    return {system: sum(p.size for p in table.parts if p.name in names) // GIB
            for system, names in PARTITIONS.items() if system in systems}


def stock(table):
    """TABLE as a tablet leaves the factory: userdata last, to the end of the disk."""
    return replace(table, parts=table.parts[:KEPT] + [replace(table.parts[KEPT], last=table.last)])


def keep_partitions(table, layout):
    """TABLE for an installation of LAYOUT that keeps Android and Linux: every partition as it is, unique GUIDs and attributes
    included. The donor plans again and refuses a difference; tables here were made with other sizes, so the installed one is the plan."""
    kind = validate(table)
    need(kind.endswith('macos') and ('linux' in kind) == ('linux' in LAYOUT_SYSTEMS[layout]),
         f'Keeping Android and Linux needs an installed {layout}; this tablet has {kind}. Install without keeping them')
    return with_nvram(table)


def commands(old, new):
    """Use the distribution GPT writer; rewrite the entries from the first one after the protected ones that changes, with the
    identity and flags NEW gives them. None when the table stays as it is."""
    same = KEPT
    while same < min(len(old.parts), len(new.parts)) and old.parts[same] == new.parts[same]:
        same += 1
    if same == len(old.parts) == len(new.parts):
        return None
    cmd = ['sgdisk', '--set-alignment=1']
    cmd += [f'--delete={p.number}' for p in old.parts[same:]]
    for p in new.parts[same:]:
        cmd += [f'--new={p.number}:{p.first}:{p.last}', f'--typecode={p.number}:{p.kind}',
                f'--change-name={p.number}:{p.name}', f'--attributes={p.number}:=:0x{p.flags}']
        if p.guid:
            cmd += [f'--partition-guid={p.number}:{p.guid}']
    return cmd + [DISK]


def mkfs_esp(first, device):
    """The command that makes a fresh ESP on DEVICE, the partition starting at sector FIRST."""
    return ['mkfs.fat', '-F', '32', '-S', str(SECTOR), '-s', '1', '-g', '1/1', '-h', str(first), '-n', ESP_LABEL, str(device)]


def store_pages(blocks):
    """The pages of the largest data store a macOS partition of BLOCKS holds: the donor's store_pages with NativeUfs's own room taken
    out, 1 GiB at the end of the partition and 4 MiB before the store (common.py pool_store). In whole MiB, as there; not whole GiB."""
    room = blocks - pad.STORE_RESERVE - 1024 - 1   # and the store's header
    pages = room * 32768 // 32769                  # one bitmap block holds 32768 pages
    while pages + -(-pages // 32768) > room:
        pages -= 1
    return pages // 256 * 256


def pool(part):
    """The data store on the macOS partition PART where NativeUfs looks for it: (first LBA, pages)."""
    pages = store_pages(part.blocks)
    need(pages >= pad.SEED_GIB_MIN * pad.GIB, f'{part.name} is too small for a macOS volume')
    return part.last + 1 - pad.STORE_RESERVE - pad.common.store_blocks(pages), pages


def factory(blocks, guid='00000000-0000-0000-0000-000000000000'):
    """The stock table of a LUN 0 of BLOCKS blocks, without the unit's own GUIDs and flags."""
    parts, first = [], 6
    for number, (name, last, kind) in enumerate((*PROTECTED, ('userdata', blocks - 6, pad.USERDATA_TYPE)), 1):
        parts.append(Partition(number, first, last, name, kind, guid))
        first = last + 1
    return Table(blocks, blocks - 6, guid, parts)


def profile_table(spec):
    """The table of a unit profile's {"policy": "sizes", "lun0_blocks", "layout", "android_gib", "linux_gib", "shared_gib"} in the shape
    of layout_pad2.triple_os(); what the sizes leave out has its default. macos_data and its store are no whole GiB."""
    known = {'policy', 'lun0_blocks', 'layout', 'android_gib', 'linux_gib', 'shared_gib'}
    need(not spec.keys() - known, f'layout_spec: unknown {", ".join(sorted(spec.keys() - known))}')
    blocks, layout = spec.get('lun0_blocks'), spec.get('layout')
    capacity, measured = pad._capacity(blocks, 'the layout spec')
    sizes = {system: spec[f'{system}_gib'] for system in ('android', 'linux', 'shared') if f'{system}_gib' in spec}
    table = plan(factory(blocks), layout, sizes)
    parts = [p for p in table.parts[KEPT:] if p.name != NVRAM_NAME]
    entries = [{'index': p.number - 1, 'number': p.number, 'name': p.name, 'first': p.first, 'last': p.last, 'blocks': p.blocks,
                'type_guid': p.kind} for p in parts]
    entries[0]['stock'] = True
    esp, macos, tail = table.part(ESP_NAME), table.part(MACOS_NAME), parts[-1].last + 1
    first, pages = pool(macos)
    return {'kind': pad.TRIPLE_OS_MARKER, 'policy': pad.POLICY_SIZES, 'blocks': blocks, 'capacity': capacity,
            'capacity_measured': measured, 'first_usable': 6, 'last_usable': table.last, 'entries': entries,
            'seed_gib': pages // pad.GIB, 'seed_pages': pages, 'window_blocks': pad.common.store_blocks(pages),
            'store_blocks': macos.blocks, 'data_store_lba': first, 'esp_first': esp.first, 'esp_blocks': esp.blocks,
            'store_bounds': (first, macos.last),
            'reserved_tail': {'first': tail, 'last': table.last, 'blocks': table.last - tail + 1},
            'tail_blocks': table.last - tail + 1, 'entries_used': len(table.parts) - (NVRAM_NAME in {p.name for p in table.parts})}


def show(table):
    print('Number  First LBA      Last LBA       Bytes           Name')
    for p in table.parts:
        print(f'{p.number:6}  {p.first:13}  {p.last:13}  {p.size:14}  {p.name}')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--head', type=Path, required=True, help='LBA 0-5 of LUN 0 (sda-gpt-head.bin of a backup set)')
    p.add_argument('--tail', type=Path, required=True, help='its last 5 or 6 LBAs (sda-gpt-tail.bin)')
    p.add_argument('--layout', choices=LAYOUTS)
    for system in ('android', 'linux', 'shared'):
        p.add_argument(f'--{system}-gib', type=int)
    a = p.parse_args()
    try:
        table = read_gpt(a.head.read_bytes(), a.tail.read_bytes())
        print(f'this tablet: {validate(table)}')
        show(table)
        if a.layout:
            sizes = {system: getattr(a, system + '_gib') for system in ('android', 'linux', 'shared')}
            new = plan(table, a.layout, {system: gib for system, gib in sizes.items() if gib is not None})
            first, pages = pool(new.part(MACOS_NAME))
            print(f'{a.layout}: {json.dumps(shares(new, a.layout))} GiB, data store {pages} pages at sector {first}')
            show(new)
    except (OSError, ValueError) as error:
        raise SystemExit(str(error)) from None


if __name__ == '__main__':
    main()
