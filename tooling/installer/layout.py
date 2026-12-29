# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/layout.py, itself from
# https://github.com/yzddmr6/onepluspad-2pro-mainline 0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf, tools/prepare-dualboot.py (adapted).
# Changed: this tablet's table and partition names (board.py, tooling/persist/layout_pad2.py), macOS between the ESP and Linux, Shared
# as a part of its own, macOS taking what the others leave, and macos_nvram last, in the tail every Piano table leaves free, so that an
# installed table takes it without moving a partition.
"""Read sgdisk reports and plan the supported board layouts. No device IO."""
import re
from dataclasses import dataclass, replace

import board
from board import layout_pad2 as pad

SECTOR = 4096
GIB = 1024 ** 3
MIB = 1024 ** 2
ALIGN = pad.ALIGN
KEPT = len(board.PROTECTED)   # the entries before userdata
ESP_NAME, MACOS_NAME, WINDOWS_NAME, LINUX_NAME, SHARED_NAME = 'esp', 'macos_data', 'windows_data', 'linux_rootfs', 'shared_data'
WINDOWS_MSR_NAME, WINDOWS_C_NAME, WINDOWS_WINRE_NAME = 'windows_msr', 'windows_c', 'windows_winre'
WINDOWS_SPLIT_NAMES = (WINDOWS_MSR_NAME, WINDOWS_C_NAME, WINDOWS_WINRE_NAME)
WINDOWS_TYPE = pad.DATA_TYPE   # Microsoft Basic Data (EBD0A0A2-B9E5-4433-87C0-68B6B72699C7)
WINDOWS_MSR_TYPE = 'E3C9E316-0B5C-4DB8-817D-F92DF00215AE'
WINDOWS_WINRE_TYPE = 'DE94BBA4-06D1-4D40-A16A-BFD50179D6AC'
# The boot guard's counters: two 4 KiB slots in the 8 MiB the partition grid gives. The boot menu finds it by this type and name.
NVRAM_NAME, NVRAM_TYPE, NVRAM_BLOCKS = 'macos_nvram', '7E0056A9-C6BC-4A77-BDBA-D5535F1C827B', ALIGN
LEGACY_LINUX = 'linux_data'   # of the layouts before the single pool; an installation replaces it with everything else
# The systems of each layout, in the order of the boot menu.
LAYOUT_SYSTEMS = {
    'macos': ('macos',),
    'android-macos': ('macos', 'android'),
    'windows-macos': ('macos', 'windows'),
    'android-windows-macos': ('macos', 'windows', 'android'),
    'linux-macos': ('macos', 'linux'),
    'android-linux-macos': ('macos', 'linux', 'android'),
    'windows-linux-macos': ('macos', 'windows', 'linux'),
    'android-windows-linux-macos': ('macos', 'windows', 'linux', 'android'),
}
LAYOUTS = tuple(LAYOUT_SYSTEMS)
# macOS last: what the others leave is its own. Shared is in every layout: it is the volume all systems open, and an update's programs
# reach macOS through it (tooling/update/piano-update.sh).
PARTITIONS = {'android': ('userdata',), 'windows': (WINDOWS_NAME, *WINDOWS_SPLIT_NAMES), 'linux': (LINUX_NAME, LEGACY_LINUX),
              'shared': (SHARED_NAME,), 'macos': (MACOS_NAME,)}
LEAST_GIB = board.LEAST_GIB
TYPES = {'userdata': pad.USERDATA_TYPE, ESP_NAME: pad.ESP_TYPE, MACOS_NAME: pad.MACOS_DATA_TYPE,
         WINDOWS_NAME: WINDOWS_TYPE, WINDOWS_MSR_NAME: WINDOWS_MSR_TYPE, WINDOWS_C_NAME: WINDOWS_TYPE,
         WINDOWS_WINRE_NAME: WINDOWS_WINRE_TYPE, LINUX_NAME: pad.LINUX_TYPE, LEGACY_LINUX: pad.LINUX_TYPE,
         SHARED_NAME: pad.SHARED_TYPE, NVRAM_NAME: NVRAM_TYPE}
ALSO_TYPES = {WINDOWS_WINRE_NAME: (WINDOWS_TYPE,)}
CFG = dict(disk=board.DISK)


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
    def size(self):
        return (self.last - self.first + 1) * SECTOR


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
        return any(p.name == name and p.kind in (TYPES[name], *ALSO_TYPES.get(name, ())) for p in self.parts)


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


def _prefix_differs(parts):
    """The number of the first partition that differs from the factory's 33, None when none does. The two partitions of an A/B
    pair may carry their type GUIDs in either order."""
    want = list(board.PROTECTED)
    have = [(p.number, p.name, p.first, p.last, p.kind) for p in parts[:KEPT]]
    for i, (*place, _) in enumerate(want[:len(have)]):
        if have[i][4] == board.ALSO.get(place[1]):
            want[i] = (*place, have[i][4])
    for i in range(len(want) - 1):
        a, b = want[i], want[i + 1]
        if a[1].endswith('_a') and b[1] == a[1][:-2] + '_b' and [h[4] for h in have[i:i + 2]] == [b[4], a[4]]:
            want[i], want[i + 1] = (*a[:4], b[4]), (*b[:4], a[4])
    return next((w[0] for w, h in zip(want, have) if w != h), None)


def usable_last(table):
    """Highest sector planned partitions may occupy: leaves room for at least a 128-entry backup GPT (sectors - 6) even
    when the factory table only reserved 64 entries (sectors - 4)."""
    return min(table.last, table.sectors - 6)


def validate(table):
    """The kind of layout TABLE has: stock, macos, windows-macos, linux-macos or windows-linux-macos (or windows/linux without macOS).
    Its partitions may have been resized since plan() made them, or be an earlier Piano layout: sizes, alignment and order are plan()'s,
    not asked here."""
    need(pad.capacity_of(table.sectors) and table.sectors - 10 <= table.last <= table.sectors - 4,
         'Only this tablet\'s UFS disk geometries are accepted; the disk has ' + geometry(table.sectors, SECTOR, table.last))
    need([p.number for p in table.parts] == list(range(1, len(table.parts) + 1)), 'Unexpected partition numbering')
    need(len({p.name for p in table.parts}) == len(table.parts), 'Duplicate partition names')
    need(len(table.parts) > KEPT, 'Missing userdata')
    differs = _prefix_differs(table.parts)
    need(differs is None, f'Protected partition {differs} differs from the supported layout; nothing was written')
    data = table.part('userdata')
    need((data.number, data.first, data.kind) == (KEPT + 1, pad.USERDATA_FIRST, TYPES['userdata']), 'userdata identity or start differs')
    placed = sorted(table.parts, key=lambda p: p.first)
    for a, b in zip(placed, placed[1:]):
        need(a.first <= a.last < b.first, 'Overlapping partitions')
    last = placed[-1]
    need(last.first <= last.last, 'Overlapping partitions')
    need(last.last <= table.last, 'Partition exceeds the disk')
    tail = table.parts[KEPT + 1:]
    for part in tail:
        need(part.name in TYPES, f'Unrecognized partition {part.name}')
        need(part.kind in (TYPES[part.name], *ALSO_TYPES.get(part.name, ())), f'Wrong type for {part.name}')
    names = {p.name for p in tail}
    need(MACOS_NAME not in names or ESP_NAME in names, 'macos_data without an esp')
    win_split = names & set(WINDOWS_SPLIT_NAMES)
    has_windows = False
    if WINDOWS_NAME in names or win_split:
        need((WINDOWS_NAME in names) != bool(win_split) and
             (not win_split or {WINDOWS_MSR_NAME, WINDOWS_C_NAME} <= win_split),
             'Incomplete or conflicting Windows partitions')
        has_windows = True
    kind = [system for system, present in (('windows', has_windows), ('linux', LINUX_NAME in names),
                                           ('macos', MACOS_NAME in names)) if present]
    return '-'.join(kind) or 'stock'


def default_gib(table, layout):
    """What each system but macOS gets unless told otherwise: tooling/persist/layout_pad2.py's default policy for this disk."""
    systems = LAYOUT_SYSTEMS[layout]
    spec = pad.default_spec(table.sectors, policy=pad.POLICY_TRIPLE_OS if 'linux' in systems else pad.POLICY_FULL_DISK_MACOS)
    sizes = dict(android=spec['userdata_gib'] if 'android' in systems else LEAST_GIB['android'], shared=board.SHARED_GIB)
    if 'windows' in systems:
        sizes['windows'] = 64 if table.sectors * SECTOR >= 450 * GIB else 48
    if 'linux' in systems:
        entries = {e['name']: e['blocks'] for e in pad.triple_os(spec)['entries']}
        sizes.update(linux=spec['linux_rootfs_gib'], shared=entries[SHARED_NAME] // pad.GIB)
    return sizes


def made(table, number, first, blocks, name):
    return Partition(number, first, first + blocks - 1, name, TYPES[name], str(pad.unique_guid(table.guid, name, number)).upper())


def with_nvram(table):
    """TABLE with macos_nvram after everything else on the disk; unchanged when it has one or nothing is free there."""
    first = pad.align8(max(p.last for p in table.parts) + 1)
    if table.has(NVRAM_NAME) or first + NVRAM_BLOCKS - 1 > usable_last(table):
        return table
    return replace(table, parts=[*table.parts, made(table, table.parts[-1].number + 1, first, NVRAM_BLOCKS, NVRAM_NAME)])


def plan(table, layout, sizes=None):
    """The table of LAYOUT on this disk, with SIZES, the GiB of its systems where they are not the default. macOS gets the rest."""
    validate(table)
    need(layout in LAYOUT_SYSTEMS, 'Unknown requested layout')
    wanted, sizes = default_gib(table, layout), dict(sizes or {})
    need(sizes.keys() <= wanted.keys(), f'Layout {layout} has no size for {", ".join(sorted(sizes.keys() - wanted.keys()))}')
    wanted.update(sizes)
    for system, gib in wanted.items():
        need(type(gib) is int and gib >= LEAST_GIB[system], f'{system} needs at least {LEAST_GIB[system]} GiB')
    user = replace(table.part('userdata'), last=pad.USERDATA_FIRST + wanted['android'] * pad.GIB - 1)
    esp_first = pad.align8(user.last + 1)
    macos_first = esp_first + board.ESP_GIB * pad.GIB
    after = sum(wanted.get(system, 0) for system in ('windows', 'linux', 'shared')) * pad.GIB
    end = (usable_last(table) + 1 - pad.TAIL_MIN) // ALIGN * ALIGN   # what the reserved tail leaves, on the partition grid
    macos_blocks = end - after - macos_first
    need(macos_blocks >= LEAST_GIB['macos'] * pad.GIB,
         f'macOS needs at least {LEAST_GIB["macos"]} GiB; these sizes leave it {max(0, macos_blocks) // pad.GIB}')
    parts = table.parts[:KEPT] + [user]
    cursor = esp_first
    for name, blocks in ((ESP_NAME, board.ESP_GIB * pad.GIB), (MACOS_NAME, macos_blocks),
                         (WINDOWS_NAME, wanted.get('windows', 0) * pad.GIB),
                         (LINUX_NAME, wanted.get('linux', 0) * pad.GIB),
                         (SHARED_NAME, wanted.get('shared', 0) * pad.GIB)):
        if blocks:
            parts.append(made(table, len(parts) + 1, cursor, blocks, name))
            cursor += blocks
    return with_nvram(replace(table, parts=parts))


def shares(table, layout):
    """The whole GiB each part of LAYOUT has in TABLE, macOS last."""
    systems = (*LAYOUT_SYSTEMS[layout], 'shared')
    return {system: sum(p.size for p in table.parts if p.name in names) // GIB
            for system, names in PARTITIONS.items() if system in systems}


def stock(table):
    """TABLE as a tablet leaves the factory: userdata last, to the end of the disk."""
    return replace(table, parts=table.parts[:KEPT] + [replace(table.part('userdata'), last=table.last)])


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
    return cmd + [CFG['disk']]


def show(table):
    print('Number  First LBA      Last LBA       Bytes           Name')
    for p in table.parts:
        print(f'{p.number:6}  {p.first:13}  {p.last:13}  {p.size:14}  {p.name}')


def mkfs_esp(first, device):
    """The command that makes a fresh ESP on DEVICE, the partition starting at sector FIRST."""
    return ['mkfs.fat', '-F', '32', '-S', str(SECTOR), '-s', '1', '-g', '1/1', '-h', str(first), '-n', board.ESP_LABEL, str(device)]


def pool(part):
    """The Data store a macOS partition PART holds, where the kernel looks for it: (first LBA, pages). NativeUfs keeps 1 GiB at the
    end of the partition and the 4 MiB before the store (tooling/persist/common.py pool_store), so the window ends at the reserve;
    its size is whole GiB."""
    blocks = part.last + 1 - part.first
    gib = (blocks - pad.STORE_RESERVE) // pad.GIB
    while gib and pad.window_blocks(gib) + pad.STORE_RESERVE + 1024 > blocks:
        gib -= 1
    need(gib >= pad.SEED_GIB_MIN, f'{part.name} is too small for a macOS volume')
    return part.last + 1 - pad.STORE_RESERVE - pad.window_blocks(gib), gib * pad.GIB
