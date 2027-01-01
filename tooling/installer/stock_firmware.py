# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The vendor files macOS's drivers need, read from this tablet's own Android partitions, which every layout keeps: super's vendor_{a,b}
and odm_{a,b}, and the image partitions the known sets name. A release carries none of them. firmware/known-sets has the digests: each
driver file is checked against the known sets, and short_name follows the set that matches more of this tablet's files.

The donor ships its vendor files; this repository keeps the owner's own (firmware/known-sets/README.md), so the installer reads them where
a build on a computer takes them from the owner's backup."""
from contextlib import contextmanager
import hashlib
import importlib.util
import json
from pathlib import Path
import time

from board import REPO
from layout import Refusal, note
import slots

SETS = REPO / 'firmware/known-sets'
SECTOR = 512
SUPER = '/dev/disk/by-partlabel/super'
MOUNTS = '/run/stock'

_spec = importlib.util.spec_from_file_location('lpunpack_min', REPO / 'tooling/firmware/lpunpack-min.py')
lpunpack = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(lpunpack)


def device_table(partitions, extents, name, device):
    """The device-mapper table of super's logical partition NAME on DEVICE."""
    first, count = next(((first, count) for n, first, count in partitions if n == name), (0, 0))
    if not count:
        raise ValueError(f'Android\'s {name} is not on this tablet: start Android once, or restore it, and try again')
    lines, at = [], 0
    for sectors, target in extents[first:first + count]:
        lines.append(f'{at} {sectors} linear {device} {target}\n')
        at += sectors
    return ''.join(lines)


def _runs_table(runs, device):
    """The device-mapper table of [(sectors, target_sector), ...] on DEVICE."""
    lines, at = [], 0
    for sectors, target in runs:
        lines.append(f'{at} {sectors} linear {device} {target}\n')
        at += sectors
    return ''.join(lines)


def location(path):
    """(partition, path in its file system) of a known set's 'vendor_a:/vendor/firmware/x'. An Android system image holds its files
    from its own root, which Android mounts at /vendor or /odm."""
    partition, _, inside = path.partition(':')
    if not inside:
        return None
    base = partition.removesuffix('_a').removesuffix('_b')
    mount = '/' + base + '/'
    return partition, inside[len(mount):] if inside.startswith(mount) else inside.lstrip('/')


class Stock:
    """The tablet's Android partitions, mounted read-only one after the other as files of them are asked for.

    When Android was updated into slot B (even if active slot was moved to A with fastboot), odm_a and vendor_a in super
    have 0 extents (or stale overwritten blocks) while odm_b, vendor_b, modem_b and bluetooth_b hold the intact system:
    root('odm_a') / root('vendor_a') / root('modem_a') / root('bluetooth_a') resolve to the populated slot automatically."""

    def __init__(self, shell):
        self.shell = shell
        self.mounted = {}
        self.resolved = {}
        self.slot_runs = None
        self.logical_names = None
        self.preferred_slot = None

    def _load_super(self):
        if self.slot_runs is not None:
            return
        with self.shell.path(SUPER).open('rb') as stream:
            try:
                per_slot = {}
                for slot in ('a', 'b'):
                    raw = slots.extents(stream, slot)
                    per_slot[slot] = {name: [(size // SECTOR, first // SECTOR) for first, size in runs]
                                      for name, runs in raw.items()}
            except (ValueError, struct.error, OSError) as error:
                try:
                    stream.seek(0)
                    partitions, ext = lpunpack.parse_metadata(stream)[:2]
                except SystemExit as lp_error:
                    raise ValueError(f'super: {lp_error}') from None
                raise ValueError(f'super: {error}') from None
        self.slot_runs = per_slot
        self.logical_names = set(per_slot['a']) | set(per_slot['b'])

    def _detect_slot(self):
        if self.preferred_slot is not None:
            return self.preferred_slot
        self._load_super()
        path = lambda name: self.shell.path('/dev/disk/by-partlabel/' + name)  # noqa: E731
        whole_a, whole_b = slots.whole(path, 'a'), slots.whole(path, 'b')
        if whole_b is True and not whole_a:
            self.preferred_slot = 'b'
            return 'b'
        if whole_a is True and not whole_b:
            self.preferred_slot = 'a'
            return 'a'
        has_a = any(self.slot_runs['a'].get(f'{p}_a') for p in ('odm', 'vendor', 'system'))
        has_b = any(self.slot_runs['b'].get(f'{p}_b') or self.slot_runs['a'].get(f'{p}_b')
                    for p in ('odm', 'vendor', 'system'))
        self.preferred_slot = 'b' if (has_b and not has_a) else 'a'
        return self.preferred_slot

    def _runs_for(self, name, slot):
        other = 'b' if slot == 'a' else 'a'
        return self.slot_runs[slot].get(name) or self.slot_runs[other].get(name) or []

    def _candidates(self, partition):
        self._load_super()
        slotted_a = partition.endswith('_a')
        base = partition[:-2] if slotted_a else partition
        is_ab_logical = f'{base}_a' in self.logical_names or f'{base}_b' in self.logical_names
        if slotted_a or (not partition.endswith('_b') and (is_ab_logical or base in ('modem', 'bluetooth', 'dsp'))):
            prefer = self._detect_slot()
            order = ('b', 'a') if prefer == 'b' else ('a', 'b')
            if is_ab_logical:
                found = [(f'{base}_{s}', runs) for s in order if (runs := self._runs_for(f'{base}_{s}', s))]
                if not found:
                    raise ValueError(f'Android\'s {partition} is not on this tablet: start Android once, or restore it, and try again')
                return found
            return [(f'{base}_{s}', None) for s in order]
        if partition in self.logical_names:
            slot = 'b' if partition.endswith('_b') else 'a'
            runs = self._runs_for(partition, slot)
            if not runs:
                raise ValueError(f'Android\'s {partition} is not on this tablet: start Android once, or restore it, and try again')
            return [(partition, runs)]
        return [(partition, None)]

    def _mount_one(self, actual, runs, check_target=False):
        place = f'{MOUNTS}/{actual}'
        if runs is not None:
            table = f'{MOUNTS}/{actual}.table'
            self.shell.path(table).parent.mkdir(parents=True, exist_ok=True)
            self.shell.path(table).write_text(_runs_table(runs, SUPER))
            # No udev runs here: mknodes makes the device's node, and clears those of removed ones.
            self.shell.run(f'dmsetup create --readonly stock-{actual} {table}; dmsetup mknodes; [ -e /dev/mapper/stock-{actual} ]')
            device, kinds = f'/dev/mapper/stock-{actual}', ('erofs', 'ext4')
        else:
            device, kinds = f'/dev/disk/by-partlabel/{actual}', ('vfat', 'ext4')
        attempts = ' || '.join(f'mount -t {kind} -o ro{",noload" if kind == "ext4" else ""} {device} {place}' for kind in kinds)
        try:
            self.shell.run(f'mkdir -p {place}; {attempts}')
            if check_target and not self.shell.path(place).exists():
                self.shell.run(f'umount {place}')
                raise RuntimeError(f'{actual} is not mounted')
        except RuntimeError:
            self.unmap(actual)
            raise
        self.mounted[actual] = self.shell.path(place)
        return self.mounted[actual]

    def root(self, partition):
        if partition in self.resolved:
            return self.mounted[self.resolved[partition]]
        if partition in self.mounted:
            self.resolved[partition] = partition
            return self.mounted[partition]
        candidates = self._candidates(partition)
        last_error = None
        for index, (actual, runs) in enumerate(candidates):
            if actual in self.mounted:
                self.resolved[partition] = actual
                return self.mounted[actual]
            try:
                mounted = self._mount_one(actual, runs, check_target=index + 1 < len(candidates))
                self.resolved[partition] = actual
                return mounted
            except RuntimeError as error:
                last_error = error
        raise last_error

    def other(self, partition):
        """The same partition of the slot that root() did not take; None where there is none or it does not mount."""
        for actual, runs in self._candidates(partition):
            if actual != self.resolved.get(partition):
                try:
                    return self.mounted.get(actual) or self._mount_one(actual, runs)
                except RuntimeError:
                    return None
        return None

    def close(self):
        self.resolved.clear()
        for partition in reversed(list(self.mounted)):
            del self.mounted[partition]
            try:
                self.shell.run(f'umount {MOUNTS}/{partition}')
                self.unmap(partition)
            except RuntimeError as error:   # what was read is read; the installer clears its own mounts before it writes the table
                print(f'WARNING {partition} is still in use: {" ".join(str(error).split())}', flush=True)

    def unmap(self, partition):
        self.shell.run(f'[ ! -e /dev/mapper/stock-{partition} ] || {{ dmsetup remove stock-{partition} && dmsetup mknodes; }}')

    def read(self, row):
        """The bytes of a known set's file ROW, None when the tablet has none at its place."""
        place = location(row.get('path', ''))
        if not place:
            return None
        path = self.root(place[0]) / place[1]
        return path.read_bytes() if path.is_file() else None


import struct  # noqa: E402


TRIES, PAUSE = 10, 0.5   # what still reads a mapping, or the disk, ends within these seconds or not before a restart


def release(shell):
    """Take away what a stopped reader left mapped or mounted: a disk in use keeps its old partition table in the kernel. The names of
    those still there after a few seconds, because something holds them."""
    found = left = sorted(node.name for node in shell.path('/dev/mapper').glob('stock-*'))
    for attempt in range(TRIES):
        if attempt and left:
            time.sleep(PAUSE)
        held = []
        for name in left:
            try:
                shell.run(f'umount {MOUNTS}/{name.removeprefix("stock-")} 2>/dev/null || :; dmsetup remove {name} && dmsetup mknodes')
            except RuntimeError as error:
                held.append(name)
                if attempt == TRIES - 1:
                    note('stale-android-mount', name=name, error=str(error)[-200:])
        left = held
    if found:
        note('stale-android-mounts', names='+'.join(found), held='+'.join(left))
    return left


@contextmanager
def stock(shell):
    reader = Stock(shell)
    try:
        yield reader
    finally:
        reader.close()


def sets():
    return [json.loads(path.read_text()) for path in sorted(SETS.glob('*.json'))]


MAX_STOCK_FIRMWARE_BYTES = 32 << 20
MAX_PINNED_FIRMWARE_BYTES = 16 << 20
MAX_FSM_PRESET_BYTES = 64 << 10
MIN_STOCK_FIRMWARE_BYTES = 64
ELF_STOCK_NAMES = frozenset({'vpu35_4v.mbn', 'vpu35_4v_unsigned.mbn', 'gen80000_zap.mbn'})


# What macOS starts without, by the last part of its name, and what is missing then: the drivers check their images themselves and leave the
# part alone. The GPU's files are not here: without them there is no picture.
OPTIONAL = {'MCU_Upgrade.bin': 'keyboard-cover', 'novatek_nt36532_piano_fw_boe.bin': 'touch-boe',
            'novatek_nt36532_piano_fw_csot.bin': 'touch-csot', 'fs19xx.fsm': 'loudspeakers', 'vpu35_4v.mbn': 'video-decoder'}
ABSENT = bytes(MIN_STOCK_FIRMWARE_BYTES)   # in the place of an embedded image the tablet does not have: no driver takes it for one


def matches(row, data):
    return data is not None and len(data) == row['bytes'] and hashlib.sha256(data).hexdigest() == row['sha256']


def _row_matches(row, data):
    if data is None or not row:
        return False
    return len(data) == row['bytes'] if row.get('informational') else matches(row, data)


def _stock_blob_valid(name, data):
    """Structural sanity and bounds check for a vendor firmware binary read from the tablet's own read-only Android
    partitions when a minor HyperOS OTA updated its digest beyond our committed known-set tables."""
    if not data:
        return False
    size = len(data)
    if name == 'fs19xx.fsm':
        return 0 < size <= MAX_FSM_PRESET_BYTES
    limit = MAX_PINNED_FIRMWARE_BYTES if name == 'vpu35_4v.mbn' else MAX_STOCK_FIRMWARE_BYTES
    if not (MIN_STOCK_FIRMWARE_BYTES <= size <= limit):
        return False
    if name in ELF_STOCK_NAMES or name.endswith(('.elf', '.mdt')):
        return data[:4] == b'\x7fELF'
    return True


def installed_set(reader):
    """The best-matching known set for the Android on this tablet. On a minor HyperOS OTA whose telling files are mixed or
    partially updated, choose the set matching more files in vendor/odm rather than refusing up front; collect() then checks
    each actually required driver firmware binary against every known set."""
    known = sets()
    rows = [{(row['pin'], row['path']): row for row in one['files'] if row.get('path') and not row.get('informational')}
            for one in known]
    shared = set.intersection(*map(set, rows)) if rows else set()
    in_super = lambda path: (location(path) or ('',))[0].removesuffix('_a').removesuffix('_b') in ('vendor', 'odm')  # noqa: E731
    telling = sorted(key for key in shared if len({one[key]['sha256'] for one in rows}) == len(rows) and in_super(key[1]))
    cache = {}

    def cached_read(sample_row):
        path = sample_row['path']
        if path not in cache:
            try:
                cache[path] = reader.read(sample_row)
            except (ValueError, RuntimeError, OSError) as error:   # a partition that is not there or does not mount has no files
                note('android-partition', path=path, error=str(error)[:200])
                cache[path] = None
        return cache[path]

    scores = [0] * len(known)
    for key in telling:
        data = cached_read(rows[0][key])
        for idx, files in enumerate(rows):
            if matches(files[key], data):
                scores[idx] += 1
    if any(scores):
        best = max(range(len(known)), key=lambda idx: scores[idx])
        return dict(known[best])

    # Minor OTA fallback: telling files changed or were mixed; score all vendor/odm known-set files before giving up.
    for idx, files in enumerate(rows):
        for key, row in sorted(files.items()):
            if in_super(key[1]) and matches(row, cached_read(row)):
                scores[idx] += 1
    if any(scores):
        best = max(range(len(known)), key=lambda idx: scores[idx])
        return dict(known[best])

    # Future OTA fallback: every vendor/odm digest is newer than our known sets, but all expected stock firmware files
    # exist and pass structural checks at their vendor/odm paths on the tablet.
    present_sets = []
    for idx, files in enumerate(rows):
        super_rows = [row for key, row in sorted(files.items()) if in_super(key[1])]
        if super_rows and all(_stock_blob_valid(row['name'], cached_read(row)) for row in super_rows):
            extra = sum(
                1 for row in known[idx].get('files', ())
                if row.get('path') and not in_super(row['path']) and _stock_blob_valid(row['name'], cached_read(row))
            )
            present_sets.append((len(super_rows), extra, idx))
    if present_sets:
        best = max(present_sets)[2]
        print(f'stock_firmware: all vendor/odm digests are newer than known sets; falling back to {known[best]["id"]}',
              flush=True)
        return dict(known[best])
    # A later Android that keeps some of its files elsewhere: collect() tells which of those that are needed it does not have.
    newest = max(known, key=lambda one: one['id'])
    note('android-firmware-set', taken=newest['id'])
    return dict(newest)


def find(reader, name):
    """The bytes of Android's file NAME, whatever they are, from the places the known sets have it; None where it has none."""
    for path in dict.fromkeys(row['path'] for one in sets() for row in one['files'] if row['name'] == name and row.get('path')):
        try:
            if data := reader.read(dict(path=path)):
                return data
        except (ValueError, RuntimeError, OSError) as error:
            note('android-partition', path=path, error=str(error)[:200])
    return None


def collect(reader, known, names, digests=()):
    """{key: bytes}: NAMES, by the last part of each, and DIGESTS, {path: SHA-256} of files a kernel collection asks for.
    Each requested file is accepted when it matches ANY known set (with unit-signed 'informational' files checked by byte
    length) or is sound by its structure, updating known['short_name'] / known['id'] to whichever set matched more files. One of OPTIONAL
    that is neither is left out and logged; without another, macOS has no picture, and that is refused."""
    candidates = [known, *(one for one in sets() if one.get('id') != known.get('id'))]
    by_name_sets = [{row['name']: row for row in one.get('files', ()) if row.get('path')} for one in candidates]
    by_digest_sets = [{row['sha256']: row for row in one.get('files', ()) if row.get('path')} for one in candidates]
    read_cache, failed = {}, {}

    def cached_read(row):
        path = row['path']
        if path not in read_cache:
            try:
                read_cache[path] = reader.read(row)
            except (ValueError, RuntimeError, OSError) as error:
                failed[path] = ' '.join(str(error).split())[:200]
                read_cache[path] = None
        return read_cache[path]

    wanted = [(name, [table.get(Path(name).name) for table in by_name_sets]) for name in names]
    wanted += [(path, [table.get(digest) or name_table.get(Path(path).name)
                       for table, name_table in zip(by_digest_sets, by_name_sets)])
               for path, digest in dict(digests).items()]
    found, missing = {}, []
    scores = [0] * len(candidates)
    for key, candidate_rows in wanted:
        matched_data = None
        for idx, row in enumerate(candidate_rows):
            if not row:
                continue
            data = cached_read(row)
            if _row_matches(row, data):
                if matched_data is None:
                    matched_data = data
                scores[idx] += 1
        if matched_data is None:
            for row in candidate_rows:
                if not row:
                    continue
                data = cached_read(row)
                if _stock_blob_valid(row['name'], data):
                    matched_data = data
                    sha = hashlib.sha256(data).hexdigest()
                    print(f'stock_firmware: accepted tablet stock {key} ({len(data)} B, sha256 {sha[:16]}...)',
                          flush=True)
                    break
        if matched_data is None:
            missing.append(key)
        else:
            found[key] = matched_data
    for path, error in failed.items():
        note('android-partition', path=path, error=error)
    for key in sorted(missing):
        if part := OPTIONAL.get(Path(key).name):
            note('android-file', file=key, without=part)
    if missing := sorted(key for key in missing if Path(key).name not in OPTIONAL):
        names = ', '.join(missing)
        raise Refusal(f'平板的安卓系统里没有显卡启动所需的文件：{names}。请先进入安卓确认它能正常开机（进不去就刷官方完整包，切勿选择 lock），再重新安装。 / '
                      f'Android\'s partitions ({known["id"]}) do not hold {names}, which the display needs. Start Android once (if it does '
                      'not start, flash the official full package, never "lock"), then install again', 'android-files', missing=names,
                      set=known['id'], errors='; '.join(failed.values()))
    if any(scores):
        best = max(range(len(candidates)), key=lambda idx: scores[idx])
        if scores[best] > scores[0]:
            known['id'] = candidates[best]['id']
            known['short_name'] = candidates[best]['short_name']
    return found
