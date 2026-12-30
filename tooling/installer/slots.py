# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 33dc48b079b14cae0fbaed21758069d8c376000a, tools/installer/slots.py.
# Changed: local.py, tooling/build/support/avbtool.py, optional chained vbmeta partitions (Piano has vbmeta_system without vbmeta_vendor),
# LP metadata v1 as well as v10, partitions of one data block, and only Android's own record says that an update is pending.
"""Which slot holds the Android that starts. The active slot does not say: fastboot --set-active moves it alone.

The systems of both slots share the space in super, so the one written last is whole and the other is not. A slot's vbmeta
names the root of each partition's hash tree, and the top block of that tree gives the same root while the partition is whole.

Whether an update is pending, with a part of the system on userdata, is what Android records in MISC and nothing else: libsnapshot
(WriteSnapshotUpdateStatus) writes it there before its own state in /metadata/ota and clears it after, so that nobody wipes userdata
in between. The hash trees only tell the slots apart. When they fit neither slot, that is "unknown", not an update.

The installer environment runs this file. It only reads, and prints one line:
SLOTS active=a|b android=a|b|updating|unknown vendor_boot_a=BYTES:SALT:SHA256|- vab=none|norecord|unreadable|STATUS:src_SLOT
      whole=a:1|0|-,b:1|0|- misfit=a:NAMES,b:NAMES
where vendor_boot_a is what vbmeta_a wants of vendor_boot_a (checked by goes_with()), vab is the record in MISC, whole says per slot
whether super holds it, and misfit why not: the partitions that do not fit, joined by "+" and with ".absent" after one that has no
blocks in super, or EMPTY (none has), OFF (verification is off), NOTREES (vbmeta describes none) or UNREADABLE."""
import hashlib
from pathlib import Path
import re
import runpy
import struct

from layout import CFG
from local import LocalFastboot, LocalSerial

AVB = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tooling/build/support/avbtool.py'))
PAGE = 4096
UNREADABLE = Exception   # whatever a later Android's metadata does to the readers here: not known is no reason to stop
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
    """Compact Virtual-A/B diagnostic token for SLOTS: 'none' or '<status>:src_<a|b|N>'; 'unreadable' and 'norecord' where MISC
    could not be read or does not hold the record, which Android makes at every start."""
    if len(misc) < (32 << 10) + 7:
        return 'unreadable'
    if struct.unpack_from('<BI', misc, 32 << 10) != (2, 0x56740AB0):
        return 'norecord'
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


def fits(super_, runs, tree):
    """Whether the partition of RUNS has the root digest that its descriptor TREE names. That is the hash of the tree's top block or,
    of a partition of one data block, which has no tree (HyperOS 4's mi_product), of that block."""
    top = block(super_, runs, tree.tree_offset if tree.tree_size else 0)
    return hashlib.new(tree.hash_algorithm, tree.salt + top).digest() == tree.root_digest


def check(path, slot):
    """(whole, misfit): whole() of SLOT, and what the SLOTS line says of a slot that is not."""
    try:
        flags, top_found = vbmeta(path(f'vbmeta_{slot}'))
        if flags:
            return None, 'OFF'
        trees = [d for d in top_found if isinstance(d, AVB['AvbHashtreeDescriptor'])]
        chained = {d.partition_name for d in top_found
                   if isinstance(d, AVB['AvbChainPartitionDescriptor']) and d.partition_name.startswith('vbmeta_')}
        for name in dict.fromkeys(('vbmeta_system', 'vbmeta_vendor', *sorted(chained))):
            candidate = path(f'{name}_{slot}')
            if name not in chained and not candidate.exists():
                continue
            c_flags, found = vbmeta(candidate)
            if c_flags:
                return None, 'OFF'
            trees += [d for d in found if isinstance(d, AVB['AvbHashtreeDescriptor'])]
        if not trees:
            return None, 'NOTREES'
        with path('super').open('rb') as super_:
            runs = extents(super_, slot)
            held = {d.partition_name: runs.get(f'{d.partition_name}_{slot}') for d in trees}
            misfit = [d.partition_name for d in trees if not fits(super_, held[d.partition_name] or (), d)]
    except UNREADABLE:
        return None, 'UNREADABLE'
    if not any(held.values()):
        return False, 'EMPTY'
    # The line is split at spaces, and its values at commas.
    return not misfit, '+'.join(re.sub(r'[^\w-]', '_', name, flags=re.A) + ('' if held[name] else '.absent') for name in misfit) or '-'


def whole(path, slot):
    """Whether super holds every partition of SLOT as its vbmeta describes it; None when that does not describe any, or has
    verification off, as with a system of one's own."""
    return check(path, slot)[0]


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
    """(android, tokens) from MISC, VBMETA and SUPER: which slot Android is in, and the vab, whole and misfit tokens of SLOTS."""
    misc = _read_head(path('misc'), (32 << 10) + 64)
    checks = {slot: check(path, slot) for slot in 'ab'}
    slots = {slot: found for slot, (found, _) in checks.items()}
    tokens = f'vab={vab_tag(misc)} whole={whole_tag(slots)} misfit=' + ','.join(f'{slot}:{why}' for slot, (_, why) in checks.items())
    return _android(misc, active, path, slots), tokens


def _android(misc, active, path, slots):
    if updating(misc, active):
        return 'updating'
    if slots.get(active) is None:
        return 'unknown'
    # The same version installed again leaves both whole. So does an update of partitions that no vbmeta describes.
    if all(slots.values()):
        same = _read_head(path('vbmeta_a'), 128 << 10) == _read_head(path('vbmeta_b'), 128 << 10)
        return active if same else 'unknown'
    return next((slot for slot in 'ab' if slots[slot]), 'unknown')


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
    state, tokens = inspect(path, active)
    return f'SLOTS active={active} android={state} vendor_boot_a={wanted(path)} {tokens}'


if __name__ == '__main__':
    print(report(LocalSerial()))
