# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-mainline
# 0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf, tools/install.py (adapted workflow).
"""Offline install and OS replacement on an exclusively held Piano store window.

All addresses in the APFS code and bundle are window-relative. Only Window
translates them into partition offsets. The installer owns the partition
and the ESP mount and supplies the boot files prepared for the new volumes.
"""
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import struct

from . import system_disk as sd
from .build_volumes import UUID
from .system_disk import memory_check

PAGE = sd.PAGE
SCAN = Path('EFI/UniXNU/scan/disk.json')


def bundle_record(bundle):
    record = json.loads((bundle / 'disk.json').read_text())
    code = bundle / 'root-code.json'
    if code.exists():
        record['root_code_sha256'] = json.loads(code.read_text())['root_code_sha256']
    return record


@dataclass(frozen=True)
class Window:
    partition: str
    offset: int       # partition-relative bytes
    pages: int
    bound_lba: int    # absolute UFS LBA, zero for the dedicated macos partition

    @property
    def size(self):
        return (1 + sd.bitmap_blocks(self.pages) + self.pages) * PAGE

    @classmethod
    def layout(cls, table):
        # layout_pad2.triple_os, the older linux_data pool, or a dedicated macos.
        table = table.get('layout', table)
        parts = [p for p in table['entries'] if p['name'] in ('macos', 'macos_data', 'linux_data')]
        if 'data_store_lba' in table:
            parts = [p for p in parts if p['first'] <= table['data_store_lba'] <= p['last']]
        part, = parts
        lo, hi = part['first'], part['last']
        if part['name'] == 'macos':
            return cls('macos', 0, sd.store_pages((hi + 1 - lo) * PAGE), 0)
        first = table['data_store_lba']
        # The 'sizes' policy fills the partition: any number of pages, seed_gib only rounds it down.
        pages = table.get('seed_pages', table['seed_gib'] * (1 << 30) // PAGE)
        result = cls(part['name'], (first - lo) * PAGE, pages, first)
        if result.size != table['window_blocks'] * PAGE or first + table['window_blocks'] > hi + 1:
            raise ValueError('store window does not fit its partition')
        return result

    def position(self, block, size):
        if block < 0 or block * PAGE + size > self.size:
            raise ValueError('I/O outside the store window')
        return self.offset + block * PAGE

    def read(self, fd, blocks):
        result = {}
        for b in blocks:
            data = os.pread(fd, PAGE, self.position(b, PAGE))
            if len(data) != PAGE:
                raise OSError(f'short store read at {b}')
            result[b] = data
        return result

    def write(self, fd, block, data):
        if os.pwrite(fd, data, self.position(block, len(data))) != len(data):
            raise OSError(f'short store write at {block}')

    def installed(self, fd, record=None, disk=None, held=()):
        system = sd.SystemUpdate(lambda blocks: self.read(fd, blocks), self.pages, record, disk, held)
        if system.store.bound_lba != self.bound_lba:
            raise ValueError('system store bound to another window')
        return system

    def publish(self, fd, update, progress=None):
        """Pages, bitmap, readback, checkpoint, then its block-zero copy. The pages are some 20 GB: all is compared with where it came from
        only once this run has seen wrong data."""
        def write(parts):
            for block, data in parts:
                self.write(fd, block, data())

        def wrong(parts):
            os.fsync(fd)
            memory_check.forget_pages(fd)
            return [(block, data) for block, data in parts
                    if (right := data()) != os.pread(fd, len(right), self.position(block, len(right)))]

        for step in update.STEPS:
            for block, data in update.blocks(step):
                self.write(fd, block, data)
                if progress and step == 'pages':
                    progress(len(data) // PAGE)
            os.fsync(fd)
            if memory_check.doubtful:
                memory_check.converge('macOS', wrong(update.parts(step)), write, wrong)
            if step == 'bitmap':
                blocks, expected = update.check
                actual = hashlib.sha256(b''.join(self.read(fd, blocks).values())).hexdigest()
                if actual != expected:
                    raise OSError('metadata or bitmap readback failed before checkpoint')

    def install(self, fd, bundle):
        """Fresh installation only. Sparse chunks describe the window, including its first empty block."""
        if os.lseek(fd, 0, os.SEEK_END) < self.offset + self.size:
            raise ValueError('partition shorter than the store window')
        bundle = Path(bundle)
        record = bundle_record(bundle)
        if record['store'] != vars(self):
            raise ValueError('bundle and destination store windows differ')
        self.write(fd, 0, bytes(PAGE))
        os.fsync(fd)
        for name in ('store.sparse', 'header.sparse'):
            with (bundle / name).open('rb') as src:
                magic, _, _, _, _, block, total, count, _ = struct.unpack('<IHHHHIIII', src.read(28))
                if (magic, block, total) != (sd.SPARSE_MAGIC, PAGE, self.size // PAGE):
                    raise ValueError('sparse image does not fit the store')
                cursor = 0
                for _ in range(count):
                    kind, _, blocks, _ = struct.unpack('<HHII', src.read(12))
                    if kind == sd.RAW:
                        for at in range(0, blocks, sd.RUN):
                            length = min(sd.RUN, blocks - at) * PAGE
                            data = src.read(length)
                            if len(data) != length:
                                raise OSError('short sparse chunk')
                            if name == 'header.sparse':
                                # Check the bitmap on the target while the store still has no valid header.
                                bitmap = self.read(fd, range(1, 1 + sd.bitmap_blocks(self.pages)))
                                digest = hashlib.sha256(data + b''.join(bitmap.values())).hexdigest()
                                if digest != record['header_bitmap_sha256']:
                                    raise OSError('header and bitmap readback failed before install')
                            self.write(fd, cursor + at, data)
                    elif kind != sd.DONT_CARE:
                        raise ValueError(f'unexpected sparse chunk {kind:#x}')
                    cursor += blocks
                os.fsync(fd)
        return record

    def update(self, partition, bundle, esp, files, mkapfs, progress=None):
        """Install the bundle's System and Preboot over an existing group, in either direction."""
        bundle = Path(bundle)
        record = bundle_record(bundle)
        with open(partition, 'r+b', buffering=0) as target:
            disk = sd.StoreImage(bundle / 'store.sparse', record['store']['pages'])
            try:
                return self.replace(target.fileno(), disk, record, esp, files, mkapfs, progress=progress)
            finally:
                disk.handle.close()

    def replace(self, fd, disk, record, esp, files, mkapfs, held=(), progress=None):
        system = self.installed(fd, record, disk, held)
        resume(esp, system)
        extra = system.complete_isc(mkapfs, UUID)
        if extra:
            self.publish(fd, extra)
        # Only the selected volumes move. Keep the installed geometry and Data/VM identities.
        current = Path(esp) / SCAN
        previous = json.loads(current.read_text()) if current.exists() else record
        if not system.differs() and previous.get('root_code_sha256') == record.get('root_code_sha256'):
            return None
        plan, update = system.replace()
        keep = {v['index']: v for v in previous['main']['volumes'] if v['index'] not in sd.SYSTEM_SLOTS}
        keep.update({v['index']: v for v in record['main']['volumes'] if v['index'] in sd.SYSTEM_SLOTS})
        _, main = sd.geometry(self.pages * PAGE)
        installed = dict(record, switch_xid=plan['xid'][1], store=vars(self), main=dict(offset=main[0], size=main[1],
                         volumes=[keep[k] for k in sorted(keep)]))
        installed.pop('header_bitmap_sha256', None)
        if 'boot' in installed:
            from .build_volumes import boot_properties
            if installed['boot'] != boot_properties(installed):
                raise ValueError('new System does not name the preserved Data group')
        stage(esp, installed, files)
        self.publish(fd, update, progress)
        if not resume(esp, self.installed(fd)):
            raise OSError('replacement checkpoint not selected')
        return plan


def _sync_dir(path):
    directory = os.open(path, os.O_RDONLY)
    try:
        os.fsync(directory)
    finally:
        os.close(directory)


def stage(esp, record, files):
    """Stage boot files first. Publish a complete recovery record before switching checkpoints."""
    esp = Path(esp)
    marker = esp / (str(SCAN) + '.NEW')
    marker.parent.mkdir(parents=True, exist_ok=True)
    marker.unlink(missing_ok=True)
    _sync_dir(marker.parent)
    for rel, source in files.items():
        dest = esp / (str(rel) + '.NEW')
        if not dest.resolve().is_relative_to(esp.resolve()):
            raise ValueError('staged file outside the ESP')
        dest.parent.mkdir(parents=True, exist_ok=True)
        memory_check.copied(source, dest)
        _sync_dir(dest.parent)
    temp = marker.with_suffix('.tmp')
    with temp.open('w') as out:
        json.dump(dict(record, staged=list(map(str, files))), out)
        out.flush()
        os.fsync(out.fileno())
    temp.replace(marker)
    _sync_dir(marker.parent)


def resume(esp, system):
    """A cut after the switch can leave any prefix of the ESP renames done."""
    esp = Path(esp)
    marker = esp / (str(SCAN) + '.NEW')
    if not marker.exists():
        return False
    record = json.loads(marker.read_text())
    # The volume UUIDs alone cannot distinguish a same-UUID Preboot repair.
    if record.get('switch_xid', system.xid) != system.xid:
        return False
    if sd.system_volumes(record) != system.system(system.installed):
        return False
    for rel in [*record['staged'], SCAN]:
        target = esp / rel
        if not target.resolve().is_relative_to(esp.resolve()):
            raise ValueError('staged file outside the ESP')
        pending = esp / (str(rel) + '.NEW')
        if pending.exists():
            pending.replace(target)
            _sync_dir(target.parent)
        elif not target.exists():
            raise OSError(f'missing staged file {rel}')
    return True
