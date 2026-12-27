#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only: an installation, an update, a reinstallation and the way back to Android with the real maint-session.py, on a tablet made of
files (the shell and the fastboot of the tablet are stand-ins; the disk images are sparse, every GUID is made up).

Two disk sizes, one with Android and Ubuntu beside macOS and one without Android. Every write is cut in the middle once: after it one copy
of each partition table is whole, nothing outside the step's own region has changed (compared by hash), the boot_a of before is still
there to go back to, and both ways on, the same step again and its rollback, end as they should.

  test-full-rollback.py [unittest arguments]"""
import contextlib
import fcntl
import hashlib
import http.client
import importlib.util
import io
import itertools
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
HOME = tempfile.mkdtemp(prefix='piano-full-rollback-')
os.environ.update(HOME=HOME, PIANO_TEST_NO_REAL_DEVICE='1', PIANO_LOCALNET_PREFLIGHT='off', PIANO_JOB_POLL='0.001',
                  PIANO_MAINT_HOST='127.0.0.1', PIANO_PERSIST_OUT=str(Path(HOME) / 'unused'))
import common  # noqa: E402
import layout_plan as plan  # noqa: E402
import test_sku_storage as sku  # noqa: E402


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ti = load('ti', HERE / 'test-install-pad2.py')
tp = ti.tp
ms = load('ms', HERE / 'maint-session.py')
packs = load('packs', HERE.parent / 'switch/test-pack-selector.py')
B, MiB = common.LBA, 1 << 20
# Smaller than the tablet's, for their many hashes: an ESP of 288 MiB (about the least a FAT32 with 4 KiB clusters can be) and boot
# partitions of 8 MiB, at the tablet's places.
ESP, REAL_ESP, BOOT, INIT_BOOT = 73728, plan.pad.ESP_BLOCKS, 8 * MiB, MiB
REAL_DEFAULTS = plan.default_gib


def default_gib(table, layout):
    with mock.patch.object(plan.pad, 'ESP_BLOCKS', REAL_ESP):        # the sizes a user leaves out
        return REAL_DEFAULTS(table, layout)


plan.default_gib, plan.pad.ESP_BLOCKS, common.ESP_BLOCKS = default_gib, ESP, ESP
common.BOOT_PARTITION_BYTES, common.BOOT_A_SIZE_512, ms.INIT_BOOT_PARTITION_BYTES = BOOT, BOOT // 512, INIT_BOOT
ms.boot_hook.pack.BOOT_PARTITION, ms.boot_hook.pack.UNSIGNED_LIMIT = BOOT, BOOT - MiB
ms.boot_hook.seal_boot_image.__defaults__ = (BOOT,)
ms.STALL = 600        # seconds without a byte: a loaded computer is no lost cable
tp.LUN4 = {name: (node, at, INIT_BOOT if name == 'init_boot_a' else BOOT) for name, (node, at, _) in tp.LUN4.items()}
ZEROS = bytes(MiB)
SERIAL = 'filebacked'
LUN4_BLOCKS = (1 << 30) // B
GUARD = 'guard'
NUMBERS = itertools.count()


def blank(data):
    return data == ZEROS[:len(data)] if len(data) <= MiB else not data.strip(b'\0')


class Killed(BaseException):
    """The computer or the tablet lost its power."""


class Tablet:
    """What maint-session.py reaches through the maintenance shell. CUT: the number of the disk write that ends half done; DROP: the same,
    but the computer goes on and only finds the tablet gone; SPOIL: the number of the write that stores something else."""

    def __init__(self, root, blocks):
        self.root, self.blocks = root, blocks
        self.writes, self.reads, self.cut, self.drop, self.spoil, self.gone = [], [], None, None, None, False

    # the disks
    def table(self):
        lun0 = self.root / 'lun0.img'
        return plan.read_either(ti.read_at(lun0, 0, 6 * B), ti.read_at(lun0, (self.blocks - 5) * B, 5 * B))

    def parts(self):
        """The partitions Linux lists: those of the primary copy, none when that is not whole (block/partitions/efi.c)."""
        header, entries = ti.read_at(self.root / 'lun0.img', B, B), ti.read_at(self.root / 'lun0.img', 2 * B, 64 * 128)
        whole = (ti.zlib.crc32(header[:16] + bytes(4) + header[20:92]) == struct.unpack_from('<I', header, 16)[0]
                 and ti.zlib.crc32(entries) == struct.unpack_from('<I', header, 88)[0])
        if not whole:
            return []
        other = bytearray(header)
        struct.pack_into('<QQ', other, 24, self.blocks - 1, 1)
        struct.pack_into('<Q', other, 72, self.blocks - 5)
        struct.pack_into('<I', other, 16, 0)
        struct.pack_into('<I', other, 16, ti.zlib.crc32(other[:92]))
        return plan.read_gpt(bytes(B) + header + entries.ljust(4 * B, b'\0'), entries.ljust(4 * B, b'\0') + bytes(other)).parts

    def nodes(self):
        lun0, lun4 = self.root / 'lun0.img', self.root / 'lun4.img'
        nodes = {'sda': (lun0, 0, self.blocks * B), 'sde': (lun4, 0, 1 << 30), 'sdf': (lun4, 0, 1 << 30)}
        nodes.update({f'sda{p.number}': (lun0, p.first * B, p.blocks * B) for p in self.parts()})
        nodes.update({node: (lun4, at, size) for node, at, size in tp.LUN4.values()})
        return nodes

    def store(self, path, start, chunks, length):
        """One write of LENGTH bytes to a disk, CHUNKS as the data comes."""
        number = len(self.writes)
        self.writes.append((path.name, start, length))
        stop = length // 2 // B * B if number in (self.cut, self.drop) else length
        at = 0
        with path.open('r+b', buffering=0) as disk:
            for data in chunks:
                data = data[:stop - at]
                if number == self.spoil and at == 0:
                    data = bytes([data[0] ^ 1]) + data[1:]
                if len(data) % B == 0 and data and blank(data):
                    fcntl.fcntl(disk.fileno(), 99, struct.pack('=IIqq', 0, 0, start + at, len(data)))   # F_PUNCHHOLE
                elif data:
                    disk.seek(start + at)
                    disk.write(data)
                at += len(data)
                if at >= stop:
                    break
        if number == self.cut:
            raise Killed
        if number == self.drop:
            self.gone = True

    def served(self, port, name):
        link = http.client.HTTPConnection('127.0.0.1', int(port), timeout=600)
        link.request('GET', '/' + name)
        reply = link.getresponse()
        if reply.status != 200:
            raise ValueError(f'GET {name}: {reply.status}')
        while data := reply.read(MiB):
            yield data

    @staticmethod
    def pieces(path):
        with path.open('rb') as stream:
            while data := stream.read(MiB):
                yield data

    def command(self, original, root, pp, argv):
        cmd, a = argv[0], argv[1:]
        try:
            if cmd == 'map':
                lines = ['lun0=sda', 'lun0_block_size=4096', f'lun0_bytes={self.blocks * B}', 'mounted=0']
                lines += [f'{name}={node} {at // 512} {size // 512}' for name, (node, at, size) in tp.LUN4.items()]
                parts = {p.name: f'sda{p.number} {p.first * 8} {p.blocks * 8}' for p in self.parts()}
                return '\n'.join(lines + [f'{name}={parts.get(name, "none")}' for name in (
                    'userdata', 'metadata', 'esp', 'macos_data', 'linux_rootfs', 'linux_data', 'shared_data', 'macos_nvram')])
            if cmd == 'fetch':
                digest, size = hashlib.sha256(), 0
                (pp / a[0]).unlink(missing_ok=True)
                with (pp / a[0]).open('wb', buffering=0) as out:
                    for data in self.served(a[2], a[0]):
                        digest.update(data)
                        size += len(data)
                        out.seek(len(data), 1) if blank(data) else out.write(data)
                    out.truncate(size)
                return f'fetched={a[0]} sha256={digest.hexdigest()} bytes={size}'
            if cmd in ('write', 'restore'):
                path, start, _ = tp.region(self.nodes(), a[1], int(a[2]), 0, int(a[3]))
                if cmd == 'write':
                    chunks, size = self.pieces(pp / a[0]), (pp / a[0]).stat().st_size
                else:
                    data = b''.join(self.served(a[4], a[0]))
                    chunks, size = iter([data]), len(data)
                self.store(path, start, chunks, size)
                return f'{cmd}={a[0]}'
            if cmd in ('discard', 'zero'):
                part = next((p for p in self.parts() if f'sda{p.number}' == a[0]), None)
                if not part or (part.name, part.first * 8, part.blocks * 8) != (a[1], int(a[2]), int(a[3])):
                    return f'error={a[0]} is not the partition {a[1]} at {a[2]}+{a[3]}'
                self.store(self.root / 'lun0.img', part.first * B, iter([]), 0)
                for at, size in extents(self.root / 'lun0.img', part.first * B, (part.last + 1) * B):
                    with (self.root / 'lun0.img').open('r+b') as disk:
                        fcntl.fcntl(disk.fileno(), 99, struct.pack('=IIqq', 0, 0, at, size))
                return f'{cmd}={a[0]}'
            if cmd == 'guard-byte':
                if a:
                    (self.root / GUARD).write_text(a[0])
                return 'guard=' + (self.root / GUARD).read_text()
            if cmd in ('hash', 'send', 'peek'):
                size = int(a[2]) * int(a[3] if len(a) > 3 else B) if cmd != 'peek' else int(a[3])
                path, start, _ = tp.region(self.nodes(), a[0], int(a[1]), 0, int(a[3] if len(a) > 3 else B) if cmd != 'peek' else B)
                self.reads.append((path.name, start, size))
        except (KeyError, ValueError, OSError) as error:
            return f'error={error}'
        return original(root, pp, argv)

    def shell(self, original, command):
        if self.gone:
            return 124, ''
        os.environ['FAKE_ROOT'] = str(self.root)
        out = []
        for part in filter(None, (c.strip() for c in command.split(';'))):
            if part.endswith('/partition') and part.startswith('cat /sys/class/block/'):
                out.append(re.search(r'(\d+)/partition$', part)[1] + '\n')
            elif part == 'blockdev --getsize64 /dev/sde':
                out.append(f'{1 << 30}\n')
            else:
                out.append(original(part))
        return (124, '') if self.gone else (0, ''.join(out))


def extents(path, start, stop):
    """(offset, length) of what is stored in a sparse file between START and STOP."""
    with path.open('rb') as disk:
        fd, at = disk.fileno(), start
        while at < stop:
            try:
                first = max(os.lseek(fd, at, os.SEEK_DATA), start)
            except OSError:          # nothing behind it
                return
            if first >= stop:
                return
            at = min(os.lseek(fd, first, os.SEEK_HOLE), stop)
            yield first, at - first


def contents(path, *but):
    """The hash of every byte of a disk outside the regions BUT, (first byte, length)."""
    digest, gaps, at = hashlib.sha256(), [], 0
    for first, length in sorted(but):
        gaps.append((at, first))
        at = first + length
    gaps.append((at, path.stat().st_size))
    with path.open('rb') as disk:
        for start, stop in gaps:
            for first, length in extents(path, start, stop):
                disk.seek(first)
                for offset in range(first, first + length, 64 * 1024):
                    data = disk.read(min(64 * 1024, first + length - offset))
                    if not blank(data):
                        digest.update(struct.pack('<Q', offset) + data)
    return digest.hexdigest()


class Unit:
    """A tablet of BLOCKS blocks with its stock table, and the computer's folders for it."""

    def __init__(self, folder):
        self.folder = Path(folder)
        self.out, self.nas, self.disk = self.folder / 'out', self.folder / 'nas', self.folder / 'tablet'
        self.lun0, self.lun4 = self.disk / 'lun0.img', self.disk / 'lun4.img'
        self.stock = self.folder / 'stock'
        self.profile = self.folder / 'profile.json'
        if self.profile.is_file():
            self.table = json.loads(self.profile.read_text())['layout']
            self.blocks = self.table['blocks']
            self.tablet = Tablet(self.disk, self.blocks)

    def copy(self, name):
        target = self.folder.parent / f'{name}-{next(NUMBERS)}'
        subprocess.run(['cp', '-cR', str(self.folder), str(target)], check=True)
        return Unit(target)

    def remove(self):
        shutil.rmtree(self.folder)

    def part(self, name):
        e = next(e for e in self.table['entries'] if e['name'] == name)
        return e['first'] * B, e['blocks'] * B

    def tables(self):
        return ti.read_at(self.lun0, 0, 6 * B), ti.read_at(self.lun0, (self.blocks - 5) * B, 5 * B)

    @property
    def table_regions(self):
        return (0, 6 * B), ((self.blocks - 5) * B, 5 * B)

    def boot_a(self):
        return ti.read_at(self.lun4, *tp.LUN4['boot_a'][1:])

    def run(self, *steps, options=(), cut=None, drop=None, spoil=None):
        """maint-session.py STEPS as the installer runs it: (exit status, or None after a power cut; what it said)."""
        with socket.create_server(('127.0.0.1', 0)) as one, socket.create_server(('127.0.0.1', 0)) as two:
            http_port, nc_port = one.getsockname()[1], two.getsockname()[1]
        tablet = self.tablet = Tablet(self.disk, self.blocks)
        tablet.cut, tablet.drop, tablet.spoil = cut, drop, spoil
        argv = ['maint-session.py', '--serial', SERIAL, '--profile', str(self.profile), '--http-port', str(http_port), '--nc-port',
                str(nc_port), *map(str, options), *steps]
        original_shell, original_tablet, real_run = tp.fake_shell, ORIGINAL_TABLET, subprocess.run

        def run(command, *args, **kwargs):
            if len(command) > 2 and command[1] == str(ms.MAINT_SHELL):
                code, out = tablet.shell(original_shell, command[2])
                return subprocess.CompletedProcess(command, code, out, '')
            return real_run(command, *args, **kwargs)

        out, code = io.StringIO(), 0
        stand_ins = types.SimpleNamespace(**{**vars(subprocess), 'run': run})
        with mock.patch.dict(os.environ, PIANO_BACKUP_DIR=str(self.nas)), mock.patch.object(sys, 'argv', argv), \
                mock.patch.object(ms, 'OUT', self.out), mock.patch.object(ms, 'subprocess', stand_ins), \
                mock.patch.object(ms.Session, 'fastboot', lambda s, *a, **k: self.fastboot(*a)), mock.patch.object(ms.Session, 'wait', lambda *a: True), \
                mock.patch.object(ms.time, 'sleep', lambda seconds: None), \
                mock.patch.object(tp, 'fake_nodes', lambda root: tablet.nodes()), \
                mock.patch.object(tp, 'fake_tablet', lambda *a: tablet.command(original_tablet, *a)), contextlib.redirect_stdout(out):
            try:
                ms.main()
            except SystemExit as error:
                code = error.code
            except Killed:
                code = None
        self.log = out.getvalue()
        return code, self.log

    def fastboot(self, *argv):
        if argv[0] == 'getvar':
            return f'{argv[1]}: {ms.ABL_EXPECT.get(argv[1], "7")}'
        self.booted = argv


ORIGINAL_TABLET = tp.fake_tablet


def android_boot(version, linux=b'Linux version 6.6.0 '):
    kernel = bytearray(packs.kernel(1 << 20))
    kernel[4096:4096 + len(linux)] = linux
    return packs.with_footer(packs.boot(bytes(kernel), os.urandom(5000)), {'com.android.build.boot.os_version': '15',
                             'com.android.build.boot.security_patch': version}, part=BOOT)


def selector(version):
    s = packs.runpy.run_path(str(HERE.parent / 'switch/pack-selector.py'))
    body = os.urandom(1008) + s['META_MAGIC'] + bytes(64) + s['SEL_TAG'] + s['SELECTOR_ARGS']
    body += bytes(-len(body) % 16) + bytes(s['SELECTOR_STACK'])
    return body + version.ljust(64, b'\1')


def make_unit(folder, blocks, layout, sizes):
    folder.mkdir()
    for name in ('out', 'nas', 'tablet', 'stock'):
        (folder / name).mkdir()
    head, tail = sku.synthetic_stock(blocks, folder.name)
    (folder / 'stock/sda-gpt-head.bin').write_bytes(head)
    (folder / 'stock/sda-gpt-tail.bin').write_bytes(tail)
    spec = {'policy': plan.pad.POLICY_SIZES, 'lun0_blocks': blocks, 'layout': layout, **{f'{name}_gib': gib for name, gib in sizes.items()}}
    pins = sku.pins_of(head, tail)
    common.write_json(folder / 'profile.json', {
        'layout_kind': plan.pad.TRIPLE_OS_MARKER, 'serial': SERIAL, 'layout_spec': spec, 'layout': plan.profile_table(spec),
        'stock_gpt': {'head_sha256': pins[0], 'tail_sha256': pins[1]}})
    unit = Unit(folder)
    table = plan.plan(plan.read_gpt(head, tail[B:]), layout, sizes)       # build-gpt-pad2.py's bytes: test_layout_plan.py
    gpt = {'esp_guid': table.part('esp').guid.lower()}
    for name, data in zip(('gpt-head.bin', 'gpt-tail.bin'), plan.render(table, head, tail[B:])):
        (unit.out / name).write_bytes(data)
        gpt[name] = {'sha256': common.sha(unit.out / name)}
    common.write_json(unit.out / 'gpt.json', gpt)

    # the tablet as it left the factory, something at both ends of each partition, and boot images
    for path, size in ((unit.lun0, blocks * B), (unit.lun4, 1 << 30)):
        with path.open('wb') as disk:
            disk.truncate(size)
    for p in plan.read_gpt(head, tail[B:]).parts:
        for at in {p.first, p.last}:
            tp.write_at(unit.lun0, at * B, os.urandom(B))
    tp.write_at(unit.lun0, 0, head)
    tp.write_at(unit.lun0, (blocks - 5) * B, tail[B:])
    primary, backup, _, _ = ti.lun4_gpt(LUN4_BLOCKS)
    tp.write_at(unit.lun4, 0, primary)
    tp.write_at(unit.lun4, (LUN4_BLOCKS - 7) * B, primary[2 * B:5 * B])
    tp.write_at(unit.lun4, (LUN4_BLOCKS - 5) * B, backup)
    images = {'boot_a': android_boot('2026-02-01'), 'boot_b': android_boot('2025-01-01')}
    images['vendor_boot_a'] = b'ANDROID! vendor_boot'.ljust(common.BOOT_PARTITION_BYTES, b'\0')
    images['init_boot_a'] = b'ANDROID! init_boot'.ljust(INIT_BOOT, b'\0')
    for name, data in images.items():
        tp.write_at(unit.lun4, tp.LUN4[name][1], data)
    (unit.disk / GUARD).write_text('0')

    # the full backup of stage 2 (backup-partitions.sh), the parts of it that are read
    for name in ('boot_a', 'vendor_boot_a', 'init_boot_a'):
        (unit.stock / f'{name}.img').write_bytes(images[name])
    common.write_json(unit.stock / 'manifest.json', {'serial': SERIAL})
    sums(unit.stock)

    # what the computer built: a selector, two UEFIs, two ESPs of one tablet
    (unit.out / 'selector.bin').write_bytes(selector(b'one'))
    for name, record in (('uefi-1.img', 'boot.json'), ('uefi-2.img', 'boot-v5.json')):
        (unit.out / name).write_bytes(packs.boot(packs.kernel(300000)))
        common.write_json(unit.out / record, {'images': {name: {'sha256': common.sha(unit.out / name)}}, 'signed': {},
                                              'fd': {'ram_window': 0x400000000}})
    for name in ('esp-1', 'esp-2'):
        ti.make_pool_esp(unit.out / f'{name}.img', unit.out / f'{name}.json', unit.table, identity=b'tablet', version=name.encode())
    record = json.loads((unit.out / 'esp-1.json').read_text())
    (unit.folder / 'header.bin').write_bytes(common.store_header_block(
        record['seed']['pages'], record['seed']['identity_sha256'], 1, flags=common.BOUND, bound_lba=unit.table['data_store_lba']))
    return unit


def sums(folder):
    names = [p.name for p in sorted(folder.iterdir()) if p.suffix in ('.img', '.bin')]
    (folder / 'SHA256SUMS.txt').write_text(''.join(f'{common.sha(folder / name)}  {name}\n' for name in names))


FIRST = ('--esp', 'esp-1.img', '--selector-bin', 'selector.bin', '--uefi-image', 'uefi-1.img')
NEXT = ('--esp', 'esp-2.img', '--selector-bin', 'selector.bin', '--uefi-image', 'uefi-2.img')


UNITS = {'three': (124552192, 'android-linux-macos', dict(android=61, linux=37, shared=5)), 'alone': (257933312, 'linux-macos', dict(linux=53))}


class Shots(dict):
    """The tablets on their way from the stock table to an installed system: [name, state], each made when it is first asked for, and
    [name, 'steps'], what each session said and whether it left the rest of the disks alone."""

    def __init__(self):
        self.ways = {name: self.install(name, *unit) for name, unit in UNITS.items()}

    def __missing__(self, key):
        for state, unit in self.ways[key[0]]:
            self[key[0], state] = unit
            if state == key[1]:
                return unit
        raise KeyError(key)

    def install(self, name, blocks, layout, sizes):
        work = Path(HOME) / 'units'
        work.mkdir(exist_ok=True)
        unit = make_unit(work / name, blocks, layout, sizes)
        yield 'stock', unit.copy(name)
        done = []

        def step(*steps, options=FIRST, regions=(), lun4=()):
            before = contents(unit.lun0, *regions), contents(unit.lun4, *lun4)
            code, log = unit.run(*steps, options=options)
            if code:
                raise RuntimeError(f'{name}: {steps} ended with {code}: {log[-2500:]}')
            done.append((steps, code, before == (contents(unit.lun0, *regions), contents(unit.lun4, *lun4)), log))

        step('abl-check', 'map', 'backup')
        yield 'backed up', unit.copy(name)
        step('gpt', regions=unit.table_regions)
        for e in unit.table['entries']:            # what the systems that stay put there; the store's place is still blank
            if e['name'] not in ('esp', 'macos_data'):
                for at in (e['first'] + 7, e['last'] - 7):
                    tp.write_at(unit.lun0, at * B, os.urandom(B))
        window = unit.table['data_store_lba'] * B, unit.table['window_blocks'] * B
        step('map', 'store-fresh', options=(*FIRST, '--store-header', unit.folder / 'header.bin'), regions=[window])
        yield 'before boot-a', unit.copy(name)
        step('map', 'boot-compose', 'boot-a', lun4=[tp.LUN4['boot_a'][1:]])
        image = state(unit).get('boot_image')
        yield 'before the mark', unit.copy(name)
        step('esp', 'check', 'slot-success-crc', options=(*FIRST, '--boot-image', image or 'none'), regions=[unit.part('esp')],
             lun4=[(0, 6 * B), ((LUN4_BLOCKS - 7) * B, 7 * B)])
        yield 'installed', unit
        yield 'steps', done


SHOTS = Shots()
unittest.addModuleCleanup(shutil.rmtree, HOME)


def state(unit):
    return json.loads((unit.out / 'session/state.json').read_text())


class Case(unittest.TestCase):
    def unit(self, name, state):
        unit = SHOTS[name, state].copy('case')
        self.addCleanup(unit.remove)
        return unit

    def ok(self, unit, *steps, **kwargs):
        code, log = unit.run(*steps, **kwargs)
        self.assertEqual(code, 0, log[-2500:])
        return log

    def refused(self, unit, message, *steps, **kwargs):
        code, log = unit.run(*steps, **kwargs)
        self.assertEqual(code, 3, log[-2500:])
        self.assertRegex(log, message)
        self.assertEqual(unit.tablet.writes, [], 'a refusal after a write')

    def every_cut(self, start, steps, options, regions, lun4, back):
        """STEPS cut in each of their writes in turn. After a cut: a whole copy of each table, the rest of both disks as it was; then
        STEPS again ends as without a cut, and BACK (a rollback) as before STEPS."""
        whole = start.copy('whole')
        self.addCleanup(whole.remove)
        first = contents(start.lun0), contents(start.lun4)
        rest = contents(start.lun0, *regions), contents(start.lun4, *lun4)
        self.ok(whole, *steps, options=options)
        last, writes = (contents(whole.lun0), contents(whole.lun4)), len(whole.tablet.writes)
        self.assertGreater(writes, 0)
        self.assertNotEqual(first, last)
        good = {table_text(start), table_text(whole)}
        for cut in range(writes):
            with self.subTest(cut=cut, of=writes):
                unit = start.copy('cut')
                self.assertIsNone(unit.run(*steps, options=options, cut=cut)[0])
                self.assertEqual((contents(unit.lun0, *regions), contents(unit.lun4, *lun4)), rest)
                self.assertIn(table_text(unit), good)
                self.assertEqual(lun4_copies(unit.lun4) - {None}, lun4_copies(unit.lun4) & {*lun4_copies(start.lun4), *lun4_copies(whole.lun4)})
                self.assertTrue(lun4_copies(unit.lun4) - {None}, 'no whole table on LUN 4')
                other = unit.copy('cut') if back else None
                self.ok(unit, *steps, options=options)
                self.assertEqual((contents(unit.lun0), contents(unit.lun4)), last)
                unit.remove()
                if back:
                    self.ok(other, *back, options=options)
                    self.assertEqual((contents(other.lun0), contents(other.lun4)), first)
                    other.remove()


def table_text(unit):
    return repr(plan.read_either(*unit.tables()))


def lun4_copies(path):
    """The entries of LUN 4's two table copies, None for one that is not whole."""
    found = set()
    for lba, entries in ((1, 2), (LUN4_BLOCKS - 1, LUN4_BLOCKS - 7)):
        header, data = ti.read_at(path, lba * B, B), ti.read_at(path, entries * B, 96 * 128)
        whole = (ti.zlib.crc32(header[:16] + bytes(4) + header[20:92]) == struct.unpack_from('<I', header, 16)[0]
                 and ti.zlib.crc32(data) == struct.unpack_from('<I', header, 88)[0])
        found.add(data if whole else None)
    return found


class Install(Case):
    def test_every_step_of_an_installation_writes_its_own_region_only(self):
        for name in ('three', 'alone'):
            for steps, code, same, log in SHOTS[name, 'steps']:
                with self.subTest(name, steps=steps):
                    self.assertEqual(code, 0, log[-2500:])
                    self.assertTrue(same, 'a region of another system changed')

    def test_what_an_installation_leaves(self):
        for name in ('three', 'alone'):
            with self.subTest(name):
                unit = SHOTS[name, 'installed']
                table = unit.tablet.table()
                self.assertEqual(table, plan.read_gpt(*unit.tables()))
                self.assertEqual(table.parts[-1].name, 'macos_nvram')
                self.assertEqual(table.parts[:33], plan.read_gpt(ti.read_at(unit.stock / 'sda-gpt-head.bin', 0, 6 * B),
                                                                 ti.read_at(unit.stock / 'sda-gpt-tail.bin', B, 5 * B)).parts[:33])
                self.assertNotEqual(table.part('macos_data').blocks % (1 << 18), 0)
                self.assertEqual(ti.sha_region(unit.lun0, *unit.part('esp')), common.sha(unit.out / 'esp-1.img'))
                android = ms.boot_hook.read_android((unit.stock / 'boot_a.img').read_bytes())
                boot = ms.boot_hook.read_android(unit.boot_a())
                self.assertEqual((boot['kernel'], boot['ramdisk'], boot['avb']['props']),
                                 (android['kernel'], android['ramdisk'], android['avb']['props']))
                self.assertEqual(boot['uefi'], ms.boot_hook.read_android((unit.out / 'uefi-1.img').read_bytes())['kernel'])
                marked, = lun4_copies(unit.lun4)
                self.assertEqual(marked[12 * 128 + 54], 0x7F)


class Cuts(Case):
    def test_partition_table(self):
        for name in ('three', 'alone'):
            unit = self.unit(name, 'backed up')
            self.every_cut(unit, ('map', 'gpt'), FIRST, unit.table_regions, (), ('rollback', 'gpt'))

    def without_guard(self, name):
        """A tablet installed before macos_nvram: the same table without it."""
        unit = self.unit(name, 'installed')
        head, tail = unit.tables()
        table = plan.read_gpt(head, tail)
        files = plan.render(plan.replace(table, parts=table.parts[:-1]), head, tail)
        gpt = json.loads((unit.out / 'gpt.json').read_text())
        for at, data, file in zip((0, unit.blocks - 5), files, ('gpt-head.bin', 'gpt-tail.bin')):
            tp.write_at(unit.lun0, at * B, data)
            (unit.out / file).write_bytes(data)
            gpt[file] = {'sha256': hashlib.sha256(data).hexdigest()}
        common.write_json(unit.out / 'gpt.json', gpt)
        self.ok(unit, '--new-backup', 'map', 'backup', options=FIRST)
        return unit, table

    def test_the_guard_partition_of_an_older_installation(self):
        for name in ('three', 'alone'):
            unit, table = self.without_guard(name)
            self.every_cut(unit, ('map', 'nvram-part'), FIRST, unit.table_regions, (), ('rollback', 'nvram-part'))
            self.ok(unit, 'map', 'nvram-part', 'check', options=FIRST)
            got = plan.read_gpt(*unit.tables())
            self.assertEqual(got.parts[:-1], table.parts[:-1])
            self.assertEqual([(p.number, p.name, p.first, p.last) for p in got.parts[-1:]],
                             [(p.number, p.name, p.first, p.last) for p in table.parts[-1:]])
            self.ok(unit, 'map', 'nvram-part', options=FIRST)
            self.assertEqual(unit.tablet.writes, [])

    def test_boot_a(self):
        unit = self.unit('three', 'before boot-a')
        self.every_cut(unit, ('map', 'boot-compose', 'boot-a'), FIRST, (), [tp.LUN4['boot_a'][1:]], ('rollback', 'boot-a'))

    def test_a_new_run_after_a_cut_keeps_the_backup_of_before(self):
        """The installer starts a new backup set with each run: not while boot_a is half written."""
        unit = self.unit('three', 'before boot-a')
        before, saved = unit.boot_a(), state(unit)['backup_name']
        self.assertIsNone(unit.run('map', 'boot-compose', 'boot-a', options=FIRST, cut=0)[0])
        self.ok(unit, '--new-backup', 'map', 'backup', 'boot-a', options=(*FIRST, '--boot-image', state(unit)['boot_image']))
        self.assertEqual(state(unit)['backup_name'], saved)
        self.ok(unit, 'rollback', 'boot-a', options=FIRST)
        self.assertEqual(unit.boot_a(), before)

    def test_a_half_written_boot_a_is_no_backup(self):
        """The session of the cut is lost: a new one does not take what boot_a holds now for the image to go back to."""
        unit = self.unit('three', 'before boot-a')
        self.assertIsNone(unit.run('map', 'boot-compose', 'boot-a', options=FIRST, cut=0)[0])
        shutil.rmtree(unit.out / 'session')
        self.refused(unit, 'is not whole', 'map', 'backup', options=FIRST)

    def test_the_mark_of_slot_a(self):
        unit = self.unit('three', 'before the mark')
        regions = [(0, 6 * B), ((LUN4_BLOCKS - 7) * B, 7 * B)]
        self.every_cut(unit, ('map', 'slot-success-crc'), FIRST, (), regions, ('rollback', 'slot-success-crc'))
        self.ok(unit, 'map', 'slot-success-crc', options=FIRST)
        self.ok(unit, 'map', 'slot-success-crc', options=FIRST)
        self.assertEqual(unit.tablet.writes, [])

    def test_the_tablet_goes_away_during_boot_a(self):
        unit = self.unit('alone', 'before boot-a')
        code, log = unit.run('map', 'boot-compose', 'boot-a', options=FIRST, drop=0)
        self.assertEqual(code, 3, log[-1500:])
        self.assertEqual(len(unit.tablet.writes), 1)
        self.ok(unit, 'rollback', 'boot-a', options=FIRST)
        self.assertEqual(unit.boot_a(), SHOTS['alone', 'before boot-a'].boot_a())

    def test_the_tablets_own_boot_a_is_back_when_a_write_does_not_read_back(self):
        unit = self.unit('three', 'before boot-a')
        before = contents(unit.lun0), contents(unit.lun4)
        code, log = unit.run('map', 'boot-compose', 'boot-a', options=FIRST, spoil=0)
        self.assertEqual(code, 3)
        self.assertIn('own boot_a is back', log)
        self.assertEqual((contents(unit.lun0), contents(unit.lun4)), before)
        unit = self.unit('three', 'before the mark')
        before = contents(unit.lun4)
        for spoil in range(4):
            code, log = unit.run('map', 'slot-success-crc', options=FIRST, spoil=spoil)
            self.assertEqual(code, 3)
            self.assertIn('put back as it was', log)
            self.assertEqual(contents(unit.lun4), before)


class MissingBackup(Case):
    def test_no_write_without_the_backup_of_before(self):
        for state, steps, name in (('backed up', ('map', 'gpt'), 'lun0-gpt-primary.img'), ('backed up', ('map', 'gpt'), 'lun0-gpt-backup.img'),
                                   ('before boot-a', ('map', 'boot-compose', 'boot-a'), 'boot_a.img')):
            with self.subTest(name):
                unit = self.unit('three', state)
                saved, = unit.nas.glob(f'*/{name}')
                data = saved.read_bytes()
                saved.unlink()
                self.refused(unit, 'backup', *steps, options=FIRST)
                saved.write_bytes(bytes(len(data)))
                self.refused(unit, 'backup', *steps, options=FIRST)

    def test_no_way_back_without_a_whole_set_of_this_tablet(self):
        unit = self.unit('three', 'installed')
        self.refused(unit, '--android-set DIR is needed', 'restore-android')
        for name, damage, message in (
                ('boot_a.img', Path.unlink, 'boot_a.img is missing'),
                ('init_boot_a.img', lambda p: p.write_bytes(b'x'), 'init_boot_a.img is missing or is not what'),
                ('sda-gpt-tail.bin', Path.unlink, 'sda-gpt-tail.bin is missing'),
                ('manifest.json', lambda p: p.write_text('{"serial": "another"}'), 'of this tablet'),
                ('manifest.json', Path.unlink, 'no complete backup set')):
            with self.subTest(name, message=message):
                other = self.unit('three', 'installed')
                damage(other.stock / name)
                self.refused(other, message, 'restore-android', options=('--android-set', other.stock))
        foreign = self.unit('three', 'installed')
        head, tail = sku.synthetic_stock(foreign.blocks, 'another tablet')
        (foreign.stock / 'sda-gpt-head.bin').write_bytes(head)
        (foreign.stock / 'sda-gpt-tail.bin').write_bytes(tail)
        sums(foreign.stock)
        self.refused(foreign, 'the set is of this disk', 'restore-android', options=('--android-set', foreign.stock))
        macos = self.unit('three', 'installed')
        (macos.stock / 'boot_a.img').write_bytes(macos.boot_a())
        sums(macos.stock)
        self.refused(macos, 'boot_a.img starts macOS', 'restore-android', options=('--android-set', macos.stock))


class RestoreAndroid(Case):
    def regions(self, unit):
        last = plan.read_gpt(ti.read_at(unit.stock / 'sda-gpt-head.bin', 0, 6 * B), ti.read_at(unit.stock / 'sda-gpt-tail.bin', B, 5 * B))
        places = [(last.part(name).first * B, last.part(name).blocks * B) for name in ('metadata', 'userdata')]
        return [*unit.table_regions, *places], [tp.LUN4[name][1:] for name in ('boot_a', 'vendor_boot_a', 'init_boot_a')]

    def test_the_factory_state_again_and_a_second_run_writes_nothing(self):
        for name in ('three', 'alone'):
            unit = self.unit(name, 'installed')
            regions, lun4 = self.regions(unit)
            rest = contents(unit.lun0, *regions), contents(unit.lun4, *lun4)
            options = ('--android-set', unit.stock)
            self.ok(unit, 'restore-android', options=options)
            self.assertEqual(rest, (contents(unit.lun0, *regions), contents(unit.lun4, *lun4)))
            stock = SHOTS[name, 'stock']
            self.assertEqual(unit.tables(), stock.tables())
            for role in ('boot_a', 'vendor_boot_a', 'init_boot_a'):
                self.assertEqual(ti.sha_region(unit.lun4, *tp.LUN4[role][1:]), common.sha(unit.stock / f'{role}.img'))
            for start, length in regions[2:]:
                self.assertEqual(ti.read_at(unit.lun0, start, 16 * MiB), bytes(16 * MiB))
            self.assertFalse((unit.out / 'installed.json').exists())
            self.ok(unit, 'restore-android', options=options)
            self.assertEqual(unit.tablet.writes, [])
            self.ok(unit, 'map', options=())                     # the next installation starts from here

    def test_a_cut_at_every_write(self):
        for name in ('three', 'alone'):
            unit = self.unit(name, 'installed')
            regions, lun4 = self.regions(unit)
            tp.write_at(unit.lun4, tp.LUN4['init_boot_a'][1], b'ANDROID! another init_boot')
            self.every_cut(unit, ('restore-android',), ('--android-set', unit.stock), regions, lun4, None)

    def test_a_wiped_first_table_header(self):
        unit = self.unit('alone', 'installed')
        tp.write_at(unit.lun0, B, bytes(B))
        self.ok(unit, 'restore-android', options=('--android-set', unit.stock))
        self.assertEqual(unit.tables(), SHOTS['alone', 'stock'].tables())

    def test_a_set_with_ubuntu_beside_android_keeps_ubuntu(self):
        unit = self.unit('three', 'installed')
        head, tail = (ti.read_at(unit.stock / f'sda-gpt-{end}.bin', *place) for end, place in (('head', (0, 6 * B)), ('tail', (B, 5 * B))))
        table = plan.read_gpt(head, tail)
        installed = plan.read_gpt(*unit.tables())
        linux = installed.part('linux_rootfs')
        parts = table.parts[:33] + [plan.replace(table.parts[33], last=linux.first - 1), plan.replace(linux, number=35)]
        new = plan.render(plan.replace(table, parts=parts), head, tail)
        (unit.stock / 'sda-gpt-head.bin').write_bytes(new[0])
        (unit.stock / 'sda-gpt-tail.bin').write_bytes(bytes(B) + new[1])
        sums(unit.stock)
        place = linux.first * B, linux.blocks * B
        before = ti.read_at(unit.lun0, place[0], 16 * B), ti.read_at(unit.lun0, place[0] + place[1] - 16 * B, 16 * B)
        self.assertTrue(any(before[0]) and any(before[1]))
        self.ok(unit, 'restore-android', options=('--android-set', unit.stock))
        self.assertEqual(plan.read_gpt(*unit.tables()).part('linux_rootfs').first, linux.first)
        self.assertEqual(before, (ti.read_at(unit.lun0, place[0], 16 * B), ti.read_at(unit.lun0, place[0] + place[1] - 16 * B, 16 * B)))


class Update(Case):
    def armed(self, name):
        unit = self.unit(name, 'installed')
        self.ok(unit, 'abl-check', 'identity-kept', 'map', 'boot-compose', 'trial-arm', '--new-backup', options=NEXT)
        self.assertEqual(unit.tablet.writes, [])
        self.assertEqual((unit.disk / GUARD).read_text(), '88')
        return unit, (*NEXT, '--boot-image', state(unit)['boot_image'])

    second = ('--new-backup', 'map', 'backup', 'trial-check', 'nvram-part', 'boot-a', 'esp-delta', 'check', 'slot-success-crc')

    def test_boot_a_and_esp_change_and_nothing_else_is_written_or_read(self):
        for name in ('three', 'alone'):
            unit, options = self.armed(name)
            old = unit.boot_a()
            rest = contents(unit.lun0, unit.part('esp')), contents(unit.lun4, tp.LUN4['boot_a'][1:])
            self.ok(unit, 'boot-trial', options=options)
            self.assertEqual(unit.booted, ('boot', str(unit.out / options[-1])))
            (unit.disk / GUARD).write_text('0')                                       # the system came up and cleared it
            self.ok(unit, *self.second, options=options)
            self.assertEqual(rest, (contents(unit.lun0, unit.part('esp')), contents(unit.lun4, tp.LUN4['boot_a'][1:])))
            self.assertEqual(ti.sha_region(unit.lun0, *unit.part('esp')), common.sha(unit.out / 'esp-2.img'))
            new = ms.boot_hook.read_android(unit.boot_a())
            self.assertEqual(new['uefi'], ms.boot_hook.read_android((unit.out / 'uefi-2.img').read_bytes())['kernel'])
            self.assertEqual(new['kernel'], ms.boot_hook.read_android(old)['kernel'])
            esp, header = unit.part('esp'), unit.table['data_store_lba'] * B
            allowed = [*unit.table_regions, esp, (header, B)]
            for disk, start, size in unit.tablet.reads:
                if disk == 'lun0.img':
                    self.assertTrue(any(a <= start and start + size <= a + n for a, n in allowed), (start // B, size))
            self.assertLess(sum(size for disk, start, size in unit.tablet.writes if disk == 'lun0.img'), 64 * MiB)
            self.ok(unit, 'rollback', 'esp-delta', options=options)
            self.ok(unit, 'rollback', 'boot-a', options=options)
            self.assertEqual(unit.boot_a(), old)
            self.assertEqual(ti.sha_region(unit.lun0, *esp), common.sha(unit.out / 'esp-1.img'))

    def test_a_write_that_does_not_read_back_goes_on_with_the_new_image(self):
        """Only the tablet's own Android is put back by itself; an earlier macOS image never is."""
        unit, options = self.armed('three')
        old = unit.boot_a()
        (unit.disk / GUARD).write_text('0')
        code, log = unit.run(*self.second, options=options, spoil=0)
        self.assertEqual(code, 3)
        self.assertIn('run boot-a again', log)
        self.assertEqual([(disk, start) for disk, start, _ in unit.tablet.writes], [('lun4.img', tp.LUN4['boot_a'][1])])
        self.assertNotEqual(unit.boot_a(), old)
        self.ok(unit, *self.second, options=options)
        self.assertEqual(unit.boot_a(), (unit.out / options[-1]).read_bytes())
        self.assertEqual(ti.sha_region(unit.lun0, *unit.part('esp')), common.sha(unit.out / 'esp-2.img'))

    def test_an_image_that_did_not_come_up_is_not_written(self):
        unit, options = self.armed('three')
        self.ok(unit, 'boot-trial', options=options)
        self.refused(unit, 'if not, boot_a keeps the image it has', *self.second, options=options)

    def test_another_identity_is_refused(self):
        unit = self.unit('three', 'installed')
        ti.make_pool_esp(unit.out / 'esp-2.img', unit.out / 'esp-2.json', unit.table, identity=b'another')
        self.refused(unit, 'serial-number, unique-chip-id would change', 'identity-kept', options=NEXT)

    def test_an_android_update_gets_the_selector_again(self):
        """A new Android was flashed, boot_a and what goes with it: the next image is made of that one."""
        unit = self.unit('three', 'installed')
        fresh = android_boot('2026-12-01')
        tp.write_at(unit.lun4, tp.LUN4['boot_a'][1], fresh)
        tp.write_at(unit.lun4, tp.LUN4['vendor_boot_a'][1], os.urandom(B))
        self.ok(unit, 'abl-check', 'identity-kept', 'map', 'boot-compose', 'trial-arm', '--new-backup', options=FIRST)
        options = (*FIRST, '--boot-image', state(unit)['boot_image'])
        (unit.disk / GUARD).write_text('0')
        self.ok(unit, *self.second[:-3], options=options)
        now, android = ms.boot_hook.read_android(unit.boot_a()), ms.boot_hook.read_android(fresh)
        self.assertEqual((now['kernel'], now['avb']['props']), (android['kernel'], android['avb']['props']))
        self.assertIsNotNone(now['uefi'])
        self.ok(unit, 'map', 'boot-compose', 'boot-a', options=FIRST)
        self.assertEqual(unit.tablet.writes, [])
        self.ok(unit, 'rollback', 'boot-a', options=options)
        self.assertEqual(unit.boot_a(), fresh)


class Reinstall(Case):
    def test_macos_starts_over_and_the_other_systems_stay(self):
        for name in ('three', 'alone'):
            unit = self.unit(name, 'installed')
            options = (*FIRST, '--store-header', unit.folder / 'header.bin')
            window = unit.table['data_store_lba'] * B, unit.table['window_blocks'] * B
            bitmap = window[0] + B
            tp.write_at(unit.lun0, bitmap, b'\xff' * B)                                # Data in use
            rest = contents(unit.lun0, window, unit.part('esp')), contents(unit.lun4, tp.LUN4['boot_a'][1:])
            self.ok(unit, 'abl-check', 'identity-kept', 'map', 'backup', 'nvram-part', 'boot-compose', '--new-backup',
                    options=options)
            self.ok(unit, 'rollback', 'store-fresh', options=options)
            image = state(unit)['boot_image']
            self.ok(unit, 'map', 'store-fresh', 'boot-a', 'esp', 'check', 'slot-success-crc', options=(*options, '--boot-image', image))
            self.assertEqual(rest, (contents(unit.lun0, window, unit.part('esp')), contents(unit.lun4, tp.LUN4['boot_a'][1:])))
            self.assertEqual(ti.read_at(unit.lun0, bitmap, B), bytes(B))
            self.assertEqual(ti.read_at(unit.lun0, window[0], B), (unit.folder / 'header.bin').read_bytes())


class GuardByte(unittest.TestCase):
    def test_only_the_guards_own_values_are_replaced(self):
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            for name in ('sdam@7000', 'sdam@7100'):
                (folder / 'tree' / name).mkdir(parents=True)
                device = folder / 'bus/nvmem/devices' / name.replace('@', '-')
                device.mkdir(parents=True)
                (device / 'of_node').symlink_to(folder / 'tree' / name)
                (device / 'nvmem').write_bytes(bytes(range(128)))
            byte = folder / 'bus/nvmem/devices/sdam-7100/nvmem'

            def run(*argv):
                done = subprocess.run(['sh', str(HERE / 'tablet.sh'), 'guard-byte', *argv], capture_output=True, text=True,
                                      env=dict(os.environ, PIANO_SYS_DIR=str(folder), PIANO_PP_DIR=str(folder / 'pp')))
                return done.stdout.strip()

            self.assertEqual(run(), 'guard=74')
            self.assertIn('error=', run('88'))
            self.assertEqual(byte.read_bytes(), bytes(range(128)))
            for old in (0, 0x50, 0x5F):
                byte.write_bytes(bytes(74) + bytes([old]) + bytes(range(75, 128)))
                self.assertEqual(run('88'), 'guard=88')
                self.assertEqual(byte.read_bytes(), bytes(74) + b'\x58' + bytes(range(75, 128)))
            self.assertEqual((folder / 'bus/nvmem/devices/sdam-7000/nvmem').read_bytes(), bytes(range(128)))


if __name__ == '__main__':
    unittest.main()
