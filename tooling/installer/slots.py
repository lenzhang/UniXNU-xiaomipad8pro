# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 33dc48b079b14cae0fbaed21758069d8c376000a, tools/installer/slots.py.
# Changed: local.py, tooling/build/support/avbtool.py, optional chained vbmeta partitions (Piano has vbmeta_system without vbmeta_vendor),
# and LP metadata v1 as well as v10.
"""Which slot holds the Android that starts. The active slot does not say: fastboot --set-active moves it alone.

The systems of both slots share the space in super, so the one written last is whole and the other is not. A slot's vbmeta
names the root of each partition's hash tree, and the top block of that tree gives the same root while the partition is whole.

The installer environment runs this file. It only reads, and prints one line:
SLOTS active=a|b android=a|b|updating|unknown vendor_boot_a=BYTES:SALT:SHA256|- vab=none|STATUS:src_SLOT whole=a:1|0|-,b:1|0|-
where vendor_boot_a is what vbmeta_a wants of vendor_boot_a (checked by goes_with()), and trailing key=value tokens expose
the Virtual-A/B misc merge state and per-slot super hashtree completeness."""
import hashlib
from pathlib import Path
import runpy
import struct

from layout import CFG
from local import LocalFastboot, LocalSerial

AVB = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tooling/build/support/avbtool.py'))
PAGE = 4096
UNREADABLE = (OSError, ValueError, LookupError, struct.error, AVB['AvbError'])
# hardware/interfaces boot/1.1/types.hal MergeStatus.
NONE, UNKNOWN, SNAPSHOTTED, MERGING, CANCELLED = 0, 1, 2, 3, 4
_VAB_STATUS_NAMES = {UNKNOWN: 'unknown', SNAPSHOTTED: 'snapshotted', MERGING: 'merging', CANCELLED: 'cancelled'}
GEOMETRY_MAGICS = (0x616C4467, 0x6C507459)
HEADER_MAGIC = 0x414C5030


def vab_info(misc):
    """(status, source) from MISC's misc_virtual_ab_message at 32 KiB, or (0, None) when none is active/recorded."""
    if len(misc) < (32 << 10) + 7:
        return 0, None
    version, magic, status, source = struct.unpack_from('<BIBB', misc, 32 << 10)
    if (version, magic) != (2, 0x56740AB0) or status == NONE:
        return 0, None
    return status, source


def vab_tag(misc):
    """Compact Virtual-A/B diagnostic token for SLOTS: 'none' or '<status>:src_<a|b|N>'."""
    status, source = vab_info(misc)
    if not status:
        return 'none'
    name = _VAB_STATUS_NAMES.get(status, f'status{status}')
    src = 'ab'[source] if source in (0, 1) else str(source)
    return f'{name}:src_{src}'


def updating(misc, active):
    """Whether part of the system is still in an update's snapshots on userdata, by the misc_virtual_ab_message Android keeps in
    MISC at 32 KiB (bootable/recovery bootloader_message.h). A snapshot whose own slot starts again is dropped
    (libboot_control.cpp GetMiscVirtualAbMergeStatus)."""
    status, source = vab_info(misc)
    return status == MERGING or (status == SNAPSHOTTED and (active not in ('a', 'b') or source != 'ab'.index(active)))


def vbmeta(path):
    """The flags and the descriptors of the vbmeta image at PATH."""
    with path.open('rb') as stream:
        data = stream.read(128 << 10)
    header = AVB['AvbVBMetaHeader'](data[:256])
    start = 256 + header.authentication_data_block_size + header.descriptors_offset
    return header.flags, AVB['parse_descriptors'](data[start:start + header.descriptors_size])


def extents(super_, slot):
    """The (first byte, bytes) runs in SUPER_ of each partition of SLOT (system/core liblp/metadata_format.h)."""
    super_.seek(PAGE)
    geo = super_.read(PAGE)
    if len(geo) < 48:
        raise ValueError('short super geometry')
    g_magic = struct.unpack_from('<I', geo, 0)[0]
    if g_magic not in GEOMETRY_MAGICS:
        raise ValueError(f'bad super geometry magic {g_magic:#x}')
    size, slot_count = struct.unpack_from('<II', geo, 40)
    idx = 'ab'.index(slot)
    if size and (not slot_count or idx < slot_count):
        super_.seek(3 * PAGE + idx * size)
        data = super_.read(size)
        if len(data) < 104 or struct.unpack_from('<I', data, 0)[0] != HEADER_MAGIC:
            if idx == 0:
                raise ValueError('missing LP metadata header')
            super_.seek(3 * PAGE)
            data = super_.read(size)
    else:
        super_.seek(0)
        head = super_.read(256 << 10)
        at = next((o for o in range(0, len(head) - 256, 4) if struct.unpack_from('<I', head, o)[0] == HEADER_MAGIC), None)
        if at is None:
            raise ValueError('missing LP metadata header')
        data = head[at:]
    h_magic, ver, header = struct.unpack_from('<III', data, 0)
    if h_magic != HEADER_MAGIC:
        raise ValueError(f'bad LP metadata magic {h_magic:#x}')
    if (ver & 0xFFFF) == 10:
        parts, count, step, runs, _, width = struct.unpack_from('<6I', data, 80)
    else:
        parts, count, runs, _, _, _ = struct.unpack_from('<6I', data, 24)
        step, width = 52, 24
    found = {}
    for at in range(header + parts, header + parts + count * step, step):
        name, _, first, number = struct.unpack_from('<36s3I', data, at)
        linear = [struct.unpack_from('<QIQ', data, header + runs + i * width) for i in range(first, first + number)]
        found[name.split(b'\0', 1)[0].decode('utf-8', 'replace')] = [
            (sector * 512, sectors * 512) for sectors, _, sector in linear]
    return found


def block(super_, runs, at):
    """The block AT bytes into the partition of RUNS; nothing past its end."""
    for first, size in runs:
        if at < size:
            super_.seek(first + at)
            return super_.read(PAGE)
        at -= size
    return b''


def whole(path, slot):
    """Whether super holds every partition of SLOT as its vbmeta describes it; None when that does not describe any, or has
    verification off, as with a system of one's own."""
    try:
        flags, top_found = vbmeta(path(f'vbmeta_{slot}'))
        if flags:
            return None
        trees = [d for d in top_found if isinstance(d, AVB['AvbHashtreeDescriptor'])]
        chained = {d.partition_name for d in top_found
                   if isinstance(d, AVB['AvbChainPartitionDescriptor']) and d.partition_name.startswith('vbmeta_')}
        for name in dict.fromkeys(('vbmeta_system', 'vbmeta_vendor', *sorted(chained))):
            candidate = path(f'{name}_{slot}')
            if name not in chained and not candidate.exists():
                continue
            c_flags, found = vbmeta(candidate)
            if c_flags:
                return None
            trees += [d for d in found if isinstance(d, AVB['AvbHashtreeDescriptor'])]
        if not trees:
            return None
        with path('super').open('rb') as super_:
            runs = extents(super_, slot)
            tops = [block(super_, runs.get(f'{d.partition_name}_{slot}', ()), d.tree_offset) for d in trees]
        return all(hashlib.new(d.hash_algorithm, d.salt + top).digest() == d.root_digest
                   for d, top in zip(trees, tops))
    except UNREADABLE:
        return None


def _read_head(path, count):
    try:
        with path.open('rb') as stream:
            return stream.read(count)
    except OSError:
        return b''


def _whole_flag(value):
    return '1' if value is True else ('0' if value is False else '-')


def whole_tag(slots_map):
    return f'a:{_whole_flag(slots_map["a"])},b:{_whole_flag(slots_map["b"])}'


def inspect(path, active):
    """Return (android_state, vab_token, whole_token) from MISC, VBMETA and SUPER."""
    misc = _read_head(path('misc'), (32 << 10) + 64)
    vab = vab_tag(misc)
    slots = {slot: whole(path, slot) for slot in 'ab'}
    w_tag = whole_tag(slots)
    if updating(misc, active):
        return 'updating', vab, w_tag
    if slots.get(active) is None:
        return 'unknown', vab, w_tag
    # The same version installed again leaves both whole. So does an update of partitions that no vbmeta describes.
    if all(slots.values()):
        same = _read_head(path('vbmeta_a'), 128 << 10) == _read_head(path('vbmeta_b'), 128 << 10)
        return (active if same else 'unknown'), vab, w_tag
    found = next((slot for slot in 'ab' if slots[slot]), None)
    state = found or ('updating' if None not in slots.values() else 'unknown')
    return state, vab, w_tag


def android(path, active):
    return inspect(path, active)[0]


def wanted(path):
    try:
        flags, found = vbmeta(path('vbmeta_a'))
    except UNREADABLE:
        return '-'
    return next((f'{d.image_size}:{d.salt.hex()}:{d.digest.hex()}' for d in found
                 if not flags and isinstance(d, AVB['AvbHashDescriptor']) and d.partition_name == 'vendor_boot'), '-')


def goes_with(image, want):
    """Whether the vendor_boot IMAGE is the one that WANT, of a SLOTS line, describes."""
    if not want or want == '-':
        return False
    size, salt, digest = want.split(':')
    with open(image, 'rb') as stream:
        return hashlib.sha256(bytes.fromhex(salt) + stream.read(int(size))).hexdigest() == digest


def report(shell):
    def path(name):
        return shell.path('/dev/disk/by-partlabel/' + name)
    active = LocalFastboot(shell, CFG['disk']).variable('current-slot')
    state, vab, w_tag = inspect(path, active)
    return f'SLOTS active={active} android={state} vendor_boot_a={wanted(path)} vab={vab} whole={w_tag}'


if __name__ == '__main__':
    print(report(LocalSerial()))
