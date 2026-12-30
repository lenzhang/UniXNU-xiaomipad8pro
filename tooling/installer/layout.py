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


class Refusal(ValueError):
    """What stops an installation, by the name of the check and what it saw: both go to the log (never a serial number or an
    address), the message to the screen."""

    def __init__(self, message, check, **seen):
        super().__init__(message)
        self.check, self.seen = check, seen


def log_line(verdict, check, seen):
    """One line of the log for a check: CHECK stop|note NAME key=value."""
    words = (f'{key}={re.sub(r"[^!-~]+", "_", str(value)) or "-"}' for key, value in seen.items())
    return ' '.join(('CHECK', verdict, check, *words))


def note(check, **seen):
    """What a check does not recognise, and no danger is known of: logged by its name, and the installation goes on."""
    print(log_line('note', check, seen), flush=True)


def need(condition, message, check=None, **seen):
    if not condition:
        raise Refusal(message, check, **seen) if check else ValueError(message)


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


def refused(zh, en):
    """The text of a partition table that is refused: what was found and one way out that works in every such state."""
    return (f'{zh}（未写入任何数据）：请用官方完整线刷包恢复澎湃 OS（切勿选择 lock），开机一次后再试。 / '
            f'{en} (nothing was written): flash the official full HyperOS package (never "lock"), start it once, then try again')


def unknown_parts(table):
    """Log what validate() lets pass, once for each start of the installer."""
    for want, p in zip(board.PROTECTED, table.parts):
        if p.kind not in (want[4], board.ALSO.get(p.name)):
            note('partition-type', number=p.number, name=p.name, type=p.kind)
    if [p.number for p in table.parts] != list(range(1, len(table.parts) + 1)):
        note('partition-numbering', numbers='+'.join(str(p.number) for p in table.parts[KEPT:]))
    for p in unrecognised(table):
        note('partition-unknown', number=p.number, name=p.name, type=p.kind, gib=p.size // GIB)


def geometry(sectors, sector, last):
    return f'{sectors} sectors of {sector} bytes, the last usable one {last}'


TABLE_UNREAD = ('没有读到完整的分区表（未写入任何数据）：请关机后重新启动安装程序再试 / The partition table could not be read in full: Missing '
                'partition identity (nothing was written). Power off, start the installer again and retry')


def parse(text):
    """Accept sgdisk's print and info records."""
    def field(pattern, source=text):
        match = re.search(pattern, source, re.M)
        need(match is not None, TABLE_UNREAD, 'table-read', missing=pattern)
        return match[1]
    sectors = int(field(r'Disk \S+: (\d+) sectors'))
    sector = int(field(r'Sector size \(logical/physical\): (\d+)/'))
    last = int(field(r'last usable sector is (\d+)'))
    need(sector == SECTOR, refused('存储的扇区大小不属于这款平板', f'Expected {SECTOR}-byte logical sectors; the disk has '
                                   f'{geometry(sectors, sector, last)}'), 'disk-size', sectors=sectors, sector=sector, last=last)
    guid = field(r'Disk identifier \(GUID\): ([A-Fa-f0-9-]+)').upper()
    # Of the row only the numbers are read: sgdisk cuts a name there after 23 characters, and names may be empty, have spaces or be the
    # same twice. `installer-device inspect` prints the records in the rows' order.
    rows = re.findall(r'^[ \t]*(\d+)[ \t]+(\d+)[ \t]+(\d+)[ \t]+[\d.]+ (?:[KMGTPE]iB|bytes)[ \t]+[0-9A-Fa-f]{4}\b', text, re.M)
    infos = []
    for match in re.finditer(r'Partition GUID code: ([\s\S]*?)(?=Partition GUID code:|\Z)', text):
        info = 'Partition GUID code: ' + match[1]
        infos.append((int(field(r'First sector: (\d+)', info)), int(field(r'Last sector: (\d+)', info)),
                      field(r"Partition name: '(.*)'[ \t]*$", info), field(r'Partition GUID code: ([A-Fa-f0-9-]+)', info).upper(),
                      field(r'Partition unique GUID: ([A-Fa-f0-9-]+)', info).upper(), field(r'Attribute flags: ([A-Fa-f0-9]+)', info)))
    need(len(rows) == len(infos), TABLE_UNREAD, 'table-read', rows=len(rows), records=len(infos))
    parts = []
    for (n, *place), (first, last_, *identity) in zip(rows, infos):
        need([int(at) for at in place] == [first, last_], TABLE_UNREAD, 'table-read', number=n)
        parts.append(Partition(int(n), first, last_, *identity))
    return Table(sectors, last, guid, parts)


def _prefix_differs(parts):
    """The number of the first partition whose number, name or place differs from the factory's 33, None when none does. Their types are
    not asked: production batches differ in them (bk07), an Android update changes them, and an installation leaves them as they are."""
    return next((want[0] for want, p in zip(board.PROTECTED, parts) if want[:4] != (p.number, p.name, p.first, p.last)), None)


def unrecognised(table):
    """The partitions behind userdata that are no part of a layout here: another tool's, or a later version's. A clean installation
    replaces them with everything else there, the other modes leave them."""
    return [p for p in table.parts[KEPT + 1:] if p.kind not in (TYPES.get(p.name), *ALSO_TYPES.get(p.name, ()))]


def usable_last(table):
    """Highest sector planned partitions may occupy: leaves room for at least a 128-entry backup GPT (sectors - 6) even
    when the factory table only reserved 64 entries (sectors - 4)."""
    return min(table.last, table.sectors - 6)


def validate(table):
    """The kind of layout TABLE has: stock, macos, windows-macos, linux-macos or windows-linux-macos (or windows/linux without macOS).
    Its partitions may have been resized since plan() made them, or be an earlier Piano layout: sizes, alignment and order are plan()'s,
    not asked here."""
    need(pad.capacity_of(table.sectors) and table.sectors - 10 <= table.last <= table.sectors - 4,
         refused('存储的大小或分区表的末尾不属于这款平板', 'Only this tablet\'s UFS disk geometries are accepted; the disk has ' +
                 geometry(table.sectors, SECTOR, table.last)), 'disk-geometry', sectors=table.sectors, last=table.last)
    need(len(table.parts) > KEPT, refused('分区表里没有 userdata', 'Missing userdata'), 'userdata', partitions=len(table.parts))
    differs = _prefix_differs(table.parts)
    if differs is not None:
        seen = table.parts[differs - 1]
        raise Refusal(refused(f'第 {differs} 个系统分区的位置或名称与这款平板出厂时不同', f'Protected partition {differs} differs from this '
                              'tablet\'s factory layout'), 'protected-partition', number=seen.number, name=seen.name, first=seen.first, last=seen.last)
    data = table.parts[KEPT]
    need((data.number, data.name, data.first, data.kind) == (KEPT + 1, 'userdata', pad.USERDATA_FIRST, TYPES['userdata']),
         refused('userdata 分区的编号或起点与这款平板出厂时不同', 'userdata identity or start differs'), 'userdata',
         number=data.number, name=data.name, first=data.first, type=data.kind)
    placed = sorted(table.parts, key=lambda p: p.first)
    for a, b in zip(placed, [*placed[1:], None]):
        need(a.first <= a.last < (b.first if b else table.last + 1), refused('分区表里有互相重叠或超出存储的分区',
             'Overlapping partitions, or one that exceeds the disk'), 'overlap', number=a.number, first=a.first, last=a.last)
    # The rest is found by its name: two of one would leave open which is meant. Other tools' names may repeat.
    ours = [p.name for p in table.parts if p.name in TYPES or p.number <= KEPT or p.name in {row[1] for row in board.PROTECTED}]
    twice = next((name for name in ours if ours.count(name) > 1), None)
    need(twice is None, refused(f'分区表里有两个名为 {twice} 的分区', f'Duplicate partition names: {twice}'), 'duplicate-name', name=twice)
    others = unrecognised(table)
    names = {p.name for p in table.parts[KEPT + 1:]} - {p.name for p in others}
    if MACOS_NAME in names and ESP_NAME not in names:
        note('macos-without-esp')
        names.remove(MACOS_NAME)   # nothing starts it
    win_split = names & set(WINDOWS_SPLIT_NAMES)
    has_windows = bool(WINDOWS_NAME in names or win_split)
    if has_windows and ((WINDOWS_NAME in names) == bool(win_split) or win_split and not {WINDOWS_MSR_NAME, WINDOWS_C_NAME} <= win_split):
        note('windows-partitions', names='+'.join(sorted(names & {WINDOWS_NAME, *WINDOWS_SPLIT_NAMES})))
    kind = [system for system, present in (('windows', has_windows), ('linux', LINUX_NAME in names),
                                           ('macos', MACOS_NAME in names)) if present]
    return '-'.join(kind) or 'stock'


def default_gib(table, layout):
    """What each system but macOS gets unless told otherwise: tooling/persist/layout_pad2.py's default policy for this disk.
    Fresh v1.2.0+ layouts do not allocate a separate visible Shared partition (updates stage through the hidden 2 GiB ESP)."""
    systems = LAYOUT_SYSTEMS[layout]
    spec = pad.default_spec(table.sectors, policy=pad.POLICY_TRIPLE_OS if 'linux' in systems else pad.POLICY_FULL_DISK_MACOS)
    sizes = dict(android=spec['userdata_gib'] if 'android' in systems else LEAST_GIB['android'])
    if 'windows' in systems:
        sizes['windows'] = 64 if table.sectors * SECTOR >= 450 * GIB else 48
    if 'linux' in systems:
        sizes['linux'] = spec['linux_rootfs_gib']
    return sizes


def made(table, number, first, blocks, name):
    return Partition(number, first, first + blocks - 1, name, TYPES[name], str(pad.unique_guid(table.guid, name, number)).upper())


def with_nvram(table):
    """TABLE with macos_nvram after everything else on the disk; unchanged when it has one or nothing is free there."""
    first = pad.align8(max(p.last for p in table.parts) + 1)
    if table.has(NVRAM_NAME) or first + NVRAM_BLOCKS - 1 > usable_last(table):
        return table
    return replace(table, parts=[*table.parts, made(table, table.parts[-1].number + 1, first, NVRAM_BLOCKS, NVRAM_NAME)])


def plan_merge_shared(table):
    """Plan non-destructive GPT deletion of shared_data and extension of its immediately preceding OS partition
    (macos_data, linux_rootfs, or unformatted windows_data), keeping prev's exact number, first LBA, type GUID,
    unique GUID, attributes and name."""
    validate(table)
    if not table.has(SHARED_NAME):
        return dict(can_merge=False, reason='shared_data is absent', merge_into=None, table=with_nvram(table))
    idx = next(i for i, p in enumerate(table.parts) if p.name == SHARED_NAME)
    shared = table.parts[idx]
    if idx <= KEPT + 1:
        return dict(can_merge=False, reason='shared_data has no preceding OS partition to merge into',
                    merge_into=None, table=with_nvram(table))
    prev = table.parts[idx - 1]
    if prev.name not in (MACOS_NAME, LINUX_NAME, WINDOWS_NAME):
        return dict(can_merge=False,
                    reason=f'shared_data follows {prev.name}, which cannot be extended safely in place',
                    merge_into=None, table=with_nvram(table))
    gap = shared.first - prev.last - 1
    if not (0 <= gap < ALIGN):
        return dict(can_merge=False,
                    reason='shared_data is separated from the preceding partition by a custom gap',
                    merge_into=None, table=with_nvram(table))
    delta_blocks = shared.last - prev.last
    if prev.name == MACOS_NAME:
        mib_blocks = MIB // SECTOR
        delta_blocks = (delta_blocks // mib_blocks) * mib_blocks
        if delta_blocks < mib_blocks:
            return dict(can_merge=False, reason='shared_data is too small to extend macos_data',
                        merge_into=None, table=with_nvram(table))
    new_prev = replace(prev, last=prev.last + delta_blocks)
    trailing = [replace(p, number=p.number - 1) for p in table.parts[idx + 1:]]
    merged = with_nvram(replace(table, parts=[*table.parts[:idx - 1], new_prev, *trailing]))
    validate(merged)
    return dict(can_merge=True, reason='', merge_into=prev.name, old_prev=prev, new_prev=new_prev,
                shared=shared, delta_blocks=delta_blocks, table=merged)


def plan(table, layout, sizes=None):
    """The table of LAYOUT on this disk, with SIZES, the GiB of its systems where they are not the default. macOS gets the rest."""
    validate(table)
    need(layout in LAYOUT_SYSTEMS, 'Unknown requested layout')
    wanted, sizes = default_gib(table, layout), dict(sizes or {})
    allowed = set(wanted) | ({'shared'} if 'shared' in sizes else set())
    need(sizes.keys() <= allowed, f'Layout {layout} has no size for {", ".join(sorted(sizes.keys() - allowed))}')
    wanted.update(sizes)
    for system, gib in wanted.items():
        need(type(gib) is int and gib >= LEAST_GIB[system], f'{system} 至少需要 {LEAST_GIB[system]} GiB（未写入任何数据）：请调大 / '
             f'{system} needs at least {LEAST_GIB[system]} GiB (nothing was written): give it more', 'system-room', system=system, gib=gib)
    user = replace(table.part('userdata'), last=pad.USERDATA_FIRST + wanted['android'] * pad.GIB - 1)
    esp_first = pad.align8(user.last + 1)
    macos_first = esp_first + board.ESP_GIB * pad.GIB
    after = sum(wanted.get(system, 0) for system in ('windows', 'linux', 'shared')) * pad.GIB
    end = (usable_last(table) + 1 - pad.TAIL_MIN) // ALIGN * ALIGN   # what the reserved tail leaves, on the partition grid
    macos_blocks = end - after - macos_first
    need(macos_blocks >= LEAST_GIB['macos'] * pad.GIB,
         f'macOS 至少需要 {LEAST_GIB["macos"]} GiB，按现在的大小只剩 {max(0, macos_blocks) // pad.GIB} GiB（未写入任何数据）：请把其他系统调小 / '
         f'macOS needs at least {LEAST_GIB["macos"]} GiB; these sizes leave it {max(0, macos_blocks) // pad.GIB} '
         '(nothing was written): make the other systems smaller', 'macos-room', gib=max(0, macos_blocks) // pad.GIB)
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
    """The whole GiB each part of LAYOUT has in TABLE, macOS last. Legacy tables that carry shared_data report it."""
    extra = ('shared',) if table.has(SHARED_NAME) else ()
    systems = (*LAYOUT_SYSTEMS[layout], *extra)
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
