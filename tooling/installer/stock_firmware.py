# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The vendor files macOS's drivers need, read from this tablet's own Android partitions, which every layout keeps: super's vendor_a
and odm_a, and the image partitions the known sets name. A release carries none of them. firmware/known-sets has the digests: a tablet's
set is the one its files are.

The donor ships its vendor files; this repository keeps the owner's own (firmware/known-sets/README.md), so the installer reads them where
a build on a computer takes them from the owner's backup."""
from contextlib import contextmanager
import hashlib
import importlib.util
import json
from pathlib import Path

from board import REPO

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


def location(path):
    """(partition, path in its file system) of a known set's 'vendor_a:/vendor/firmware/x'. An Android system image holds its files
    from its own root, which Android mounts at /vendor or /odm."""
    partition, _, inside = path.partition(':')
    if not inside:
        return None
    mount = '/' + partition.removesuffix('_a') + '/'
    return partition, inside[len(mount):] if inside.startswith(mount) else inside.lstrip('/')


class Stock:
    """The tablet's Android partitions, mounted read-only one after the other as files of them are asked for."""

    def __init__(self, shell):
        self.shell = shell
        self.mounted = {}
        self.logical = None

    def root(self, partition):
        if partition in self.mounted:
            return self.mounted[partition]
        if self.logical is None:
            with self.shell.path(SUPER).open('rb') as stream:
                try:
                    self.logical = lpunpack.parse_metadata(stream)[:2]
                except SystemExit as error:
                    raise ValueError(f'super: {error}') from None
        place = f'{MOUNTS}/{partition}'
        if any(name == partition for name, *_ in self.logical[0]):
            table = f'{MOUNTS}/{partition}.table'
            self.shell.path(table).parent.mkdir(parents=True, exist_ok=True)
            self.shell.path(table).write_text(device_table(*self.logical, partition, SUPER))
            # No udev runs here: mknodes makes the device's node, and clears those of removed ones.
            self.shell.run(f'dmsetup create --readonly stock-{partition} {table}; dmsetup mknodes; [ -e /dev/mapper/stock-{partition} ]')
            device, kinds = f'/dev/mapper/stock-{partition}', ('erofs', 'ext4')
        else:
            device, kinds = f'/dev/disk/by-partlabel/{partition}', ('vfat', 'ext4')
        attempts = ' || '.join(f'mount -t {kind} -o ro{",noload" if kind == "ext4" else ""} {device} {place}' for kind in kinds)
        try:
            self.shell.run(f'mkdir -p {place}; {attempts}')
        except RuntimeError:
            self.unmap(partition)
            raise
        self.mounted[partition] = self.shell.path(place)
        return self.mounted[partition]

    def close(self):
        for partition in list(self.mounted):
            self.shell.run(f'umount {MOUNTS}/{partition}')
            self.unmap(partition)
            del self.mounted[partition]

    def unmap(self, partition):
        self.shell.run(f'[ ! -e /dev/mapper/stock-{partition} ] || {{ dmsetup remove stock-{partition}; dmsetup mknodes; }}')

    def read(self, row):
        """The bytes of a known set's file ROW, None when the tablet has none at its place."""
        place = location(row.get('path', ''))
        if not place:
            return None
        path = self.root(place[0]) / place[1]
        return path.read_bytes() if path.is_file() else None


@contextmanager
def stock(shell):
    reader = Stock(shell)
    try:
        yield reader
    finally:
        reader.close()


def sets():
    return [json.loads(path.read_text()) for path in sorted(SETS.glob('*.json'))]


def matches(row, data):
    return data is not None and len(data) == row['bytes'] and hashlib.sha256(data).hexdigest() == row['sha256']


def installed_set(reader):
    """The known set of the Android on this tablet: the one whose files it has where the sets differ."""
    known = sets()
    rows = [{(row['pin'], row['path']): row for row in one['files'] if row.get('path') and not row.get('informational')} for one in known]
    shared = set.intersection(*map(set, rows))
    telling = sorted(key for key in shared if len({one[key]['sha256'] for one in rows}) == len(rows) and
                     location(key[1])[0] in ('vendor_a', 'odm_a'))
    for key in telling:
        data = reader.read(rows[0][key])
        for one, files in zip(known, rows):
            if matches(files[key], data):
                return one
    raise ValueError('The Android on this tablet is none this version knows (' + ', '.join(one['id'] for one in known) +
                     '): its drivers\' files cannot be told apart. Update or restore Android and try again')


def collect(reader, known, names, digests=()):
    """{key: bytes}: NAMES, by the last part of each, and DIGESTS, {path: SHA-256} of files a kernel collection asks for. A file signed
    for one tablet (the zap shader, "informational" in the sets) is known by its length."""
    by_name = {row['name']: row for row in known['files'] if row.get('path')}
    by_digest = {row['sha256']: row for row in known['files'] if row.get('path')}
    found, missing = {}, []
    wanted = [(name, by_name.get(Path(name).name)) for name in names]
    wanted += [(path, by_digest.get(digest)) for path, digest in dict(digests).items()]
    for key, row in wanted:
        data = row and reader.read(row)
        if data is None or not (len(data) == row['bytes'] if row.get('informational') else matches(row, data)):
            missing.append(key)
        else:
            found[key] = data
    if missing:
        raise ValueError(f'Android\'s partitions ({known["id"]}) do not hold {", ".join(sorted(missing))}')
    return found
