#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only fixtures. All maintenance and installed commands are intercepted."""
import contextlib
import hashlib
import io
import json
import lzma
import os
from pathlib import Path
import plistlib
import random
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock
import uuid
import zlib

import qualify_nvram_pathb as q

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

C = q.common.by_path('path_b_fixtures', q.HERE / 'test-nvram-path-b.py')
ESP_START, ESP_BLOCKS, DISK_BLOCKS = 325000, 66000, 400000
BOOT1 = str(uuid.UUID(int=1))
BOOT2 = str(uuid.UUID(int=2))
KEY = q.KEY.encode()
KC_PATH = 'EFI/UniXNU/Payloads/kernel.macho'
KC = b'\0'.join((q.nvram_path_b.KC_MARKER, KEY, q.RECEIPT.encode(), q.BOOT_RECEIPT.encode(), b''))
ARGS = 'data-persist=2 native-ufs-root=1 native-ufs-pool-only=1 piano-boot-args=macos'
# Other spellings of the qualification key, among them the ad-hoc name that an
# untracked driver wrote on 2026-12-12 instead of using this kit. None is the marker.
IMPOSTORS = (b'piano-qual-token', b'piano-nvram-qualifier', b'Piano-NVRAM-Qual')
NAMESPACED = b'40a0ddd2-77f8-4392-b4a3-1e7304206516:piano-nvram-qual'
UNACCEPTED = IMPOSTORS + (NAMESPACED,)
NONCE = '20261212T190053Z-0123456789abcdef0123456789abcdef'
# Evidence events that exist only after the kit has begun a media mutation.
MUTATIONS = ('initializing eight zero blocks', 'initializing eight unformatted tail blocks',
             '32 KiB provisioned and verified through partition and LUN 0',
             'applying ESP-only sector delta', 'original ESP restored and verified', 'ESP activation verified')
# The kit's refusal when either 16 KiB slot opens with the Path B format header.
HEADER_REFUSAL = 'a 16 KiB tail slot begins with the Path B format header'


def gpt_esp(path):
    C.disk_image(path, disk_blocks=DISK_BLOCKS, esp_first=ESP_START, esp_last=ESP_START + ESP_BLOCKS - 1)


def nxsb(blocks):
    block = bytearray(q.B)
    struct.pack_into('<4sIQ', block, 32, b'NXSB', q.B, blocks)
    return block


def record():
    seed = b'DBRDISK1' + struct.pack('<IIQQ', 1, q.B, C.PAGES * q.B, 0)
    seed_info = q.common.seed_info(seed)
    return seed, {'default': 'main', 'image': 'base.img', 'partition': {'first_lba': ESP_START, 'blocks': ESP_BLOCKS},
                  'seed': seed_info, 'store': {
                      'partition': 'macos_data', 'partition_first_lba': C.DATA_FIRST, 'partition_last_lba': C.DATA_LAST,
                      'first_lba': C.STORE_FIRST, 'last_lba': C.STORE_FIRST + seed_info['store_blocks'] - 1,
                      'reserve_blocks': 262144, 'blocks': seed_info['store_blocks']}}


def adt(proxy, tail=b'', binding=None):
    props = [('name', b'chosen\0'), ('nvram-proxy-data', proxy),
             ('nvram-bank-size', struct.pack('<I', 8192)), ('nvram-bank-count', struct.pack('<I', 1))]
    if tail:
        props.append(('piano-boot-args-macos', tail))
    if binding:
        props.append((q.nvram_path_b.PROP, binding))
    chosen = [[[name, len(value), value, None] for name, value in props], []]
    return q.BOOT_ARGS.serialize([[['name', 1, b'\0', None]], [chosen]])


def proxy(nonce=None, common=8144):
    return chrp_proxy([KEY + b'=' + nonce.encode() + b'\0'] if nonce else [], common)


def chrp_proxy(rows, common=8144):
    """One CHRP bank whose common partition holds exactly the NUL-terminated `rows`."""
    bank = bytearray(8192)
    struct.pack_into('<H', bank, 2, 2)
    bank[4:9] = b'nvram'
    struct.pack_into('<H', bank, 34, (common + 16) // 16)
    bank[36:42] = b'common'
    at = 48
    for row in rows:
        bank[at:at + len(row)] = row
        at += len(row)
    for at in (0, 32):
        bank[at] = 0x70
        total = sum(bank[at:at + 16])
        while total > 255:
            total = (total & 255) + (total >> 8)
        bank[at + 1] = total
    struct.pack_into('<I', bank, 16, zlib.adler32(bank[20:]))
    return bytes(bank)


def fake_firmware(path, content):
    packed = lzma.compress(content, format=lzma.FORMAT_ALONE)
    path.write_bytes((24 + len(packed)).to_bytes(3, 'little') + b'\x02' + q.FD_TOOLS.LZMA_GUID +
                     struct.pack('<HH', 24, 1) + packed)


def make_fat(path, files):
    env = dict(os.environ, LC_ALL='en_US.UTF-8', MTOOLS_SKIP_CHECK='1')

    def run(*cmd):
        return subprocess.run(cmd, check=True, capture_output=True, env=env)

    run('mformat', '-C', '-F', '-S', '5', '-M', '4096', '-T', str(ESP_BLOCKS), '-h', '1', '-s', '1',
        '-c', '1', '-H', str(ESP_START), '-i', str(path), '::')
    run('mmd', '-i', str(path), '::/EFI', '::/EFI/UniXNU', '::/EFI/UniXNU/Payloads')
    for i, (target, content) in enumerate(files.items()):
        src = path.parent / f'file-{i}'
        src.write_bytes(content)
        run('mcopy', '-i', str(path), str(src), f'::/{target}')


def mock_maintenance(test):
    """A RAM-maintenance double over the fixture disk, with a writable ESP copy."""
    class MockMaintenance:
        def __init__(self):
            self.outer = test
            self.esp = test.work / 'live-esp.img'
            shutil.copyfile(test.root / 'base.img', self.esp)
            self.data_writes, self.esp_writes = [], []
            self.boots = 0

        def locate(self):
            return DISK_BLOCKS, {'lun0': 'sda', 'esp': f'sda35 {ESP_START * 8} {ESP_BLOCKS * 8}',
                                 'macos_data': f'sda36 {C.DATA_FIRST * 8} {(C.DATA_LAST - C.DATA_FIRST + 1) * 8}'}

        def read(self, at, count):
            if ESP_START <= at < ESP_START + ESP_BLOCKS:
                return C.read_at(self.esp, at - ESP_START, count)
            return C.read_at(self.outer.disk, at, count)

        def esp_sha(self, node, first, count):
            self.outer.assertEqual((node, first, count), ('sda35', ESP_START, ESP_BLOCKS))
            return q.common.sha(self.esp)

        def write_blocks(self, layout, node, number, start, size, rel, before, payload, _host):
            self.outer.assertEqual(self.read(start + rel, len(before) // q.B), before)
            if number == layout['data_number']:
                self.outer.assertEqual((node, start, size), ('sda36', C.DATA_FIRST, C.DATA_LAST - C.DATA_FIRST + 1))
                self.outer.assertEqual((start + rel, len(payload)), (C.NVRAM_FIRST, 8 * q.B))
                self.data_writes.append(start + rel)
                C.write_at(self.outer.disk, start + rel, payload)
            else:
                self.outer.assertEqual((node, number, start, size), ('sda35', 35, ESP_START, ESP_BLOCKS))
                self.esp_writes.append(rel)
                C.write_at(self.esp, rel, payload)

        def boot_installed(self, _layout):
            self.boots += 1

    return MockMaintenance()


def events_of(log):
    """Evidence event names, or none when a run stopped before its first record."""
    return [json.loads(line)['event'] for line in log.read_text().splitlines()] if log.exists() else []


def leftover():
    """Ciphertext-like bytes for the eight reserved blocks: no Path B header opens either slot."""
    raw = bytearray(random.Random(0xFBE).randbytes(2 * q.SLOT))
    raw[511] = raw[9000] = raw[16384] = raw[32767] = 0
    return bytes(raw)


def sha_outside(path, first, count):
    """SHA-256 of the whole LUN image with one run of blocks left out."""
    hasher = hashlib.sha256()
    with path.open('rb') as stream:
        for at, blocks in ((0, first), (first + count, DISK_BLOCKS - first - count)):
            stream.seek(at * q.B)
            remaining = blocks * q.B
            while remaining:
                chunk = stream.read(min(remaining, 8 << 20))
                hasher.update(chunk)
                remaining -= len(chunk)
    return hasher.hexdigest()


class GeometryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='qualify-nvram-assets-')
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.root = Path(cls.tmp.name)
        cls.seed, cls.rec = record()
        cls.menu = ('[boot]\ndefault = "main"\n[[entry]]\nid = "main"\ntype = "xnu"\n'
                    'path = "Payloads/kernel.macho"\ninitrd = "Payloads/seed.img"\n'
                    f'args = "{ARGS}"\n').encode()
        cls.files = {KC_PATH: KC, KC_PATH + '.adt': adt(proxy()), KC_PATH + '.trustcache': b'trust',
                     'EFI/UniXNU/Payloads/seed.img': cls.seed, 'EFI/UniXNU/unixnu.toml': cls.menu,
                     'EFI/UniXNU/unrelated': b'rollback-payload'}
        make_fat(cls.root / 'base.img', cls.files)
        cls.rec['sha256'] = q.common.sha(cls.root / 'base.img')
        cls.record_file = cls.root / 'base.json'
        cls.record_file.write_text(json.dumps(cls.rec))
        cls.fd = cls.root / 'mock.fd'
        fake_firmware(cls.fd, q.nvram_path_b.PROP.encode() + b'\0' + KEY + b'\0')

    def setUp(self):
        self.tmp_disk = tempfile.TemporaryDirectory(prefix='qualify-nvram-disk-')
        self.addCleanup(self.tmp_disk.cleanup)
        self.work = Path(self.tmp_disk.name)
        self.disk = self.work / 'lun0.img'
        self.fresh_disk()

    def fresh_disk(self):
        """Recreate the fixture LUN 0 with an empty Path B aperture."""
        gpt_esp(self.disk)
        header = q.common.store_header_block(C.PAGES, self.rec['seed']['identity_sha256'], 7, flags=q.common.SELF_CONTAINED,
                                             bound_lba=C.STORE_FIRST)
        C.write_at(self.disk, C.STORE_FIRST, header)
        C.write_at(self.disk, C.STORE_FIRST + 1, b'\x01' + bytes(q.B - 1))
        C.write_at(self.disk, C.STORE_FIRST + 2, nxsb(C.PAGES))

    def provisioned_pair(self, name):
        """The initial slot pair that the production tool binds to this fixture disk."""
        (self.work / name).mkdir()
        _, region, _ = q.build_slots(self.geometry(), self.rec, self.work / name)
        return region.read_bytes()

    def offline_check(self, name):
        """Run the dispatcher's offline CLI; return its process, evidence directory and events."""
        out = self.work / name
        result = subprocess.run([str(q.HERE / 'qualify-nvram-pathb.sh'), '--check', '--unit', 'pad1', '--record',
                                 str(self.record_file), '--firmware', str(self.fd), '--lun-image', str(self.disk),
                                 '--evidence', str(out), '--runner', '/invalid/never-run', '--maint-host', 'invalid'],
                                capture_output=True, text=True)
        return result, out, events_of(out / 'evidence.jsonl')

    def geometry(self, guid=C.TEST_UUID):
        return q.geometry(lambda at, count: C.read_at(self.disk, at, count), DISK_BLOCKS, self.rec, guid)

    def test_exact_tail_and_production_initial_pair(self):
        layout = self.geometry()
        binding, region, action = q.build_slots(layout, self.rec, self.work)
        self.assertEqual((layout['tail'], layout['apfs_bytes'], action), (C.NVRAM_FIRST, C.PAGES * q.B, 'prepare'))
        self.assertEqual(binding.read_bytes()[8:24], C.TEST_UUID.bytes_le)
        self.assertEqual(len(region.read_bytes()), 32768)
        self.assertEqual(C.read_at(self.disk, C.NVRAM_FIRST, 8), bytes(32768))

    def test_c_activation_preflight_preserves_readable_degraded_pairs(self):
        binding, region, _ = q.build_slots(self.geometry(), self.rec, self.work)

        def preflight(bank):
            return subprocess.run([self.work / 'path-b-image', 'qualify', binding, region],
                                  input=bank, capture_output=True)

        self.assertEqual(preflight(proxy(common=2048)).returncode, 0)
        self.assertIn(b'no space', preflight(proxy(common=64)).stderr)
        self.assertIn(b'existing qualification marker', preflight(proxy('old')).stderr)
        self.assertIn(b'invalid CHRP', preflight(bytes(8192)).stderr)
        C.write_at(region, 3, b'torn')
        before = region.read_bytes()
        self.assertIn(b'cannot reserve', preflight(proxy()).stderr)
        self.assertEqual(region.read_bytes(), before)

    def test_unit_profile_record_and_media_must_correspond(self):
        layout = SimpleNamespace(lun0_blocks=DISK_BLOCKS, data_store_lba=C.STORE_FIRST,
                                 esp_first=ESP_START, esp_blocks=ESP_BLOCKS, esp_number=35,
                                 table={'seed_gib': C.PAGES / 262144, 'entries': [
                                     dict(name='macos_data', number=36, first=C.DATA_FIRST, last=C.DATA_LAST)]})
        with mock.patch.object(q.unit_profile, 'profile_of', return_value=layout):
            self.assertIs(q.check_profile(self.record_file, self.rec), layout)
            different = self.rec | {'store': self.rec['store'] | {'first_lba': C.STORE_FIRST + 1}}
            with self.assertRaisesRegex(q.Stop, 'unit profile differs'):
                q.check_profile(self.record_file, different)
        with self.assertRaisesRegex(q.Stop, 'LUN 0 size'):
            q.geometry(None, DISK_BLOCKS + 1, self.rec, profile=layout)
        layout.esp_number = 37
        with self.assertRaisesRegex(q.Stop, 'partition numbers'):
            q.geometry(lambda at, count: C.read_at(self.disk, at, count), DISK_BLOCKS, self.rec, profile=layout)

    def test_occupied_unrecognized_region_is_refused(self):
        C.write_at(self.disk, C.NVRAM_FIRST + 7, b'occupied')
        with self.assertRaisesRegex(q.Stop, 'no committed slot'):
            q.build_slots(self.geometry(), self.rec, self.work)

    def test_wrong_unit_and_apfs_collision_are_refused(self):
        with self.assertRaisesRegex(q.Stop, 'GUID differs'):
            self.geometry(uuid.UUID(int=2))
        C.write_at(self.disk, C.DATA_FIRST, nxsb(C.DATA_LAST - C.DATA_FIRST + 1))
        with self.assertRaisesRegex(q.Stop, 'raw APFS container.*overlaps'):
            self.geometry()

    def test_logical_apfs_extent_and_gpt_bounds_are_refused(self):
        C.write_at(self.disk, C.STORE_FIRST + 2, nxsb(C.PAGES + 1))
        with self.assertRaisesRegex(q.Stop, 'APFS container exceeds'):
            self.geometry()
        self.rec['store']['partition_last_lba'] -= 1
        try:
            with self.assertRaisesRegex(q.Stop, 'GPT entry differs'):
                self.geometry()
        finally:
            self.rec['store']['partition_last_lba'] += 1

    def test_both_tables_must_pass_production_crc(self):
        header = bytearray(C.read_at(self.disk, DISK_BLOCKS - 1, 1))
        header[16] ^= 1
        C.write_at(self.disk, DISK_BLOCKS - 1, header)
        with self.assertRaisesRegex(q.Stop, 'GPT header'):
            self.geometry()

    def test_do_not_follow_bad_array_pointers_or_read_past_bad_crc(self):
        header = bytearray(C.read_at(self.disk, 1, 1))
        struct.pack_into('<Q', header, 72, 100)
        struct.pack_into('<I', header, 16, 0)
        struct.pack_into('<I', header, 16, zlib.crc32(header[:92]))
        C.write_at(self.disk, 1, header)
        reads = []

        def read(at, count):
            reads.append(at)
            return C.read_at(self.disk, at, count)

        with self.assertRaisesRegex(q.Stop, 'GPT array overlaps'):
            q.geometry(read, DISK_BLOCKS, self.rec)
        self.assertEqual(reads, [1, DISK_BLOCKS - 1])
        gpt_esp(self.disk)
        C.write_at(self.disk, 2, b'bad')
        with self.assertRaisesRegex(q.Stop, 'GPT array CRC'):
            q.geometry(read, DISK_BLOCKS, self.rec)
        self.assertEqual(reads[2:], [1, DISK_BLOCKS - 1, 2])

    def test_missing_binary_markers_and_admitted_args(self):
        with self.assertRaisesRegex(q.Stop, 'KC marker and receipt=False'):
            q.compatible_esp(self.files | {KC_PATH: q.nvram_path_b.KC_MARKER}, self.rec, self.fd)
        stale = self.work / 'stale.fd'
        fake_firmware(stale, q.nvram_path_b.PROP.encode() + b'\0')
        with self.assertRaisesRegex(q.Stop, 'restore and marker=False'):
            q.compatible_esp(self.files, self.rec, stale)
        for tail in (b'data-persist=1\0', b'data-store-lba=17\0', b'log-reserve=1023\0',
                     b'data-store-replace=1\0', b'native-ufs-root-part=macos_data\0'):
            with self.subTest(tail=tail), self.assertRaisesRegex(q.Stop, 'safely resume'):
                q.compatible_esp(self.files | {KC_PATH + '.adt': adt(proxy(), tail)}, self.rec, self.fd)
        q.compatible_esp(self.files | {KC_PATH + '.adt': adt(proxy(), b'optional-future=5\0')},
                         self.rec | {'new_optional_field': 1}, self.fd)

    def test_full_offline_cli_stages_only_adt(self):
        out = self.work / 'checked'
        result = subprocess.run([str(q.HERE / 'qualify-nvram-pathb.sh'), '--check', '--unit', 'pad2', '--record',
                                 str(self.record_file), '--firmware', str(self.fd), '--lun-image', str(self.disk),
                                 '--evidence', str(out), '--runner', '/invalid/never-run', '--maint-host', 'invalid'],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('offline check only', result.stdout)
        staged = q.read_esp(out / 'path-b-esp.img', q.read_json(out / 'path-b-esp.json'))
        values = {p[0]: p[2] for p in q.BOOT_ARGS.chosen(q.BOOT_ARGS.load(staged[KC_PATH + '.adt']))[0]}
        self.assertEqual(values[q.nvram_path_b.PROP], (out / 'nvram-binding.bin').read_bytes() + bytes(24))
        self.assertEqual(staged | {KC_PATH + '.adt': self.files[KC_PATH + '.adt']}, self.files)
        self.assertEqual(q.common.sha(self.root / 'base.img'), self.rec['sha256'])
        self.assertEqual(C.read_at(self.disk, C.NVRAM_FIRST, 8), bytes(32768))

    def test_staging_retry_is_identical_with_another_host_timestamp(self):
        parts = q.compatible_esp(self.files, self.rec, self.fd)
        def stage(name, timestamp):
            ev = q.Evidence(self.work / name)
            binding, _, _ = q.build_slots(self.geometry(), self.rec, ev.path)
            with mock.patch.dict(os.environ, SOURCE_DATE_EPOCH=timestamp), contextlib.redirect_stdout(io.StringIO()):
                path = q.stage_esp(self.root / 'base.img', self.files, self.rec, parts, binding, ev.path, ev)
            return q.read_json(path)['sha256']
        self.assertEqual(stage('a', '1700000000'), stage('b', '1800000000'))

    def test_provision_and_repeat_preserve_all_other_bytes(self):
        maint = mock_maintenance(self)
        files = self.files
        rec = self.rec
        a = SimpleNamespace(esp=self.root / 'base.img', disk_guid=C.TEST_UUID, unit='pad1', serve_host='fixture',
                            firmware=self.fd)
        before = self.geometry()['captures']

        with contextlib.redirect_stdout(io.StringIO()):
            first = q.Evidence(self.work / 'first')
            raw = q.provision(a, rec, files, q.compatible_esp(files, rec, self.fd), first, maint)
            a.esp = first.path / 'path-b-esp.img'
            rec = q.read_json(first.path / 'path-b-esp.json')
            first_esp_writes = list(maint.esp_writes)
            files = q.read_esp(a.esp, rec)
            second = q.Evidence(self.work / 'second')
            self.assertEqual(q.provision(a, rec, files, q.compatible_esp(files, rec, self.fd), second, maint), raw)
        self.assertEqual(maint.data_writes, [C.NVRAM_FIRST])
        self.assertTrue(first_esp_writes)
        self.assertEqual(maint.esp_writes, first_esp_writes)
        self.assertEqual(maint.boots, 2)
        after = self.geometry()['captures']
        self.assertEqual(before | {(C.NVRAM_FIRST, 8): after[C.NVRAM_FIRST, 8]}, after)

    def test_interrupted_esp_delta_reverses_known_sectors(self):
        before, after = bytes(q.B), b'x' * q.B
        medium = [before] * 2
        ev = q.Evidence(self.work / 'interruption')

        def write(_layout, node, num, start, size, rel, old, new, _host):
            self.assertEqual((node, num, start, size, old), ('sda35', 35, 900, 2, medium[rel]))
            medium[rel] = new
            if rel == 1 and new == after:
                raise q.Stop('simulated link drop after write')

        maint = SimpleNamespace(write_blocks=write, read=lambda at, count: medium[at - 900],
                                esp_sha=lambda *_: 'old' if medium == [before, before] else 'partial')
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(q.Stop, 'simulated link drop'):
            q.replace_esp(maint, {'esp_number': 35}, 'sda35', {'first_lba': 900, 'blocks': 2},
                          [(0, before, after), (1, before, after)], 'old', 'new', 'fixture', ev)
        self.assertEqual(medium, [before, before])
        self.assertIn('original ESP restored and verified', ev.log.read_text())

    def test_raw_maintenance_write_guard_and_shell_syntax(self):
        maint = q.Maintenance('fixture')
        maint.disk = 'sda'
        layout = self.geometry()
        commands = []

        def command(args, timeout=120):
            words = shlex.split(args)
            self.assertEqual(words[:2], ['sh', '-c'])
            subprocess.run(['sh', '-n', '-c', words[2]], check=True)
            commands.append(words[2])
            return 'verified=1\n'

        with mock.patch.object(q.http.server, 'HTTPServer') as server, mock.patch.object(maint, 'tool') as transfer, \
             mock.patch.object(maint, 'run', side_effect=command):
            server.return_value.__enter__.return_value.server_port = 1234
            payload = bytes([7]) * q.B * 8
            maint.write_blocks(layout, 'sda36', 36, C.DATA_FIRST, C.DATA_LAST - C.DATA_FIRST + 1,
                               C.NVRAM_FIRST - C.DATA_FIRST, bytes(len(payload)), payload, 'fixture')
            transfer.assert_called_once()
            for count in (1, 3, 17, 256):
                data = bytes(count * q.B)
                maint.write_blocks(layout, 'sda35', 35, ESP_START, ESP_BLOCKS, 11, data, data, 'fixture')
                script = commands.pop()
                self.assertIn(f'of=/dev/sda35 bs=4096 seek=11 count={count} conv=notrunc,fsync', script)
                self.assertEqual(script.count(f'h /dev/sda35 11 {count})'), 2)
                self.assertIn(f'h /dev/sda {ESP_START + 11} {count})', script)
                self.assertIn(f'h /dev/sda {C.NVRAM_FIRST} 8)', script)
            with self.assertRaisesRegex(q.Stop, 'unexpected geometry'):
                maint.write_blocks(layout, 'sda36', 36, C.DATA_FIRST, 4, 0, bytes(len(payload)), payload, 'fixture')
        self.assertEqual(len(commands), 1)
        self.assertIn(f'of=/dev/sda36 bs=4096 seek={C.NVRAM_FIRST - C.DATA_FIRST} count=8 conv=notrunc,fsync',
                      commands[0])
        self.assertIn(f'h /dev/sda {C.NVRAM_FIRST} 8', commands[0])
        self.assertIn(q.digest(layout['captures'][1, 1]), commands[0])

    def test_unaccepted_key_is_inert_in_preflight_and_esp_admission(self):
        binding, region, _ = q.build_slots(self.geometry(), self.rec, self.work)
        sealed = region.read_bytes()
        tail = C.read_at(self.disk, C.NVRAM_FIRST, 8)
        adt_path = KC_PATH + '.adt'

        def preflight(bank):
            return subprocess.run([self.work / 'path-b-image', 'qualify', binding, region],
                                  input=bank, capture_output=True)

        def admission(bank):
            try:
                return q.compatible_esp(self.files | {adt_path: adt(bank)}, self.rec, self.fd)[-1]
            except q.Stop as exc:
                return str(exc)

        # Only the tracked key holding a valid marker is a marker.
        refused = preflight(proxy(NONCE))
        self.assertEqual(refused.returncode, 1)
        self.assertIn(b'existing qualification marker', refused.stderr)
        self.assertIn('empty qualification marker', admission(proxy(NONCE)))
        # Every other spelling is inert boot state. It does not block the
        # production preflight, is admitted unchanged, and is never a marker.
        for key in IMPOSTORS:
            with self.subTest(key=key):
                bank = chrp_proxy([key + b'=' + NONCE.encode() + b'\0'])
                result = preflight(bank)
                self.assertEqual((result.returncode, result.stderr), (0, b''))
                self.assertEqual(admission(bank), bank)
        # A GUID-qualified spelling is inert for the codec too. Admission still
        # refuses it: the variable name ends with the tracked key.
        bank = chrp_proxy([NAMESPACED + b'=' + NONCE.encode() + b'\0'])
        self.assertEqual(preflight(bank).returncode, 0)
        self.assertIn('empty qualification marker', admission(bank))
        # The tracked key with a value the codec does not review is not a marker either.
        for value in ('', 'has space', 'tab\there', 'x' * 65):
            with self.subTest(value=value):
                bank = chrp_proxy([KEY + b'=' + value.encode() + b'\0'])
                self.assertEqual(preflight(bank).returncode, 0)
                self.assertIn('empty qualification marker', admission(bank))
        self.assertEqual(region.read_bytes(), sealed)
        self.assertEqual(C.read_at(self.disk, C.NVRAM_FIRST, 8), tail)

        # Staging carries an unaccepted variable through as boot state. Only the ADT changes.
        leftover = chrp_proxy([IMPOSTORS[0] + b'=' + NONCE.encode() + b'\0'])
        files = self.files | {adt_path: adt(leftover)}
        disk, base = q.common.sha(self.disk), q.common.sha(self.root / 'base.img')
        ev = q.Evidence(self.work / 'staged')
        staged_binding, _, _ = q.build_slots(self.geometry(), self.rec, ev.path)
        with contextlib.redirect_stdout(io.StringIO()):
            path = q.stage_esp(self.root / 'base.img', files, self.rec, q.compatible_esp(files, self.rec, self.fd),
                               staged_binding, ev.path, ev)
        staged = q.read_esp(path.with_suffix('.img'), q.read_json(path))
        self.assertEqual({p: v for p, v in staged.items() if p != adt_path},
                         {p: v for p, v in files.items() if p != adt_path})
        values = {p[0]: p[2] for p in q.BOOT_ARGS.chosen(q.BOOT_ARGS.load(staged[adt_path]))[0]}
        self.assertEqual(values['nvram-proxy-data'], leftover)
        self.assertEqual(values[q.nvram_path_b.PROP], staged_binding.read_bytes() + bytes(24))
        self.assertNotIn(KEY + b'=', staged[adt_path])
        self.assertFalse([event for event in events_of(ev.log) if event in MUTATIONS])
        self.assertEqual((q.common.sha(self.disk), q.common.sha(self.root / 'base.img')), (disk, base))

    def test_ambiguous_nonzero_tail_is_refused_without_disk_mutation(self):
        def generation(number):
            return q.common.store_header_block(C.PAGES, self.rec['seed']['identity_sha256'], number,
                                               flags=q.common.SELF_CONTAINED, bound_lba=C.STORE_FIRST)

        def pair(name):
            raw = self.provisioned_pair(name)
            C.write_at(self.disk, C.NVRAM_FIRST, raw)
            return raw

        def pair_then(edit):
            return lambda name: (pair(name), edit())

        variants = {
            # Neither empty nor a committed pair. The kit never initializes over such bytes.
            'garbage': (lambda name: C.write_at(self.disk, C.NVRAM_FIRST, bytes(range(256)) * 128), 'no committed slot'),
            'one-byte': (lambda name: C.write_at(self.disk, C.NVRAM_FIRST + 7, b'\x01'), 'no committed slot'),
            # A pair that does not name exactly one active slot for this Data store.
            'equal-sequence': (lambda name: C.write_at(self.disk, C.NVRAM_FIRST, pair(name)[:16384] * 2), 'no committed slot'),
            'foreign-generation': (pair_then(lambda: C.write_at(self.disk, C.STORE_FIRST, generation(8))), 'no committed slot'),
            # Readable, but the other slot's wear record is unknown, so no transaction may be reserved.
            'unknown-budget': (pair_then(lambda: C.write_at(self.disk, C.NVRAM_FIRST + 7, b'\xff' * q.B)), 'cannot reserve'),
        }
        parts = q.compatible_esp(self.files, self.rec, self.fd)
        a = SimpleNamespace(esp=self.root / 'base.img', disk_guid=C.TEST_UUID, unit='pad1', serve_host='fixture',
                            firmware=self.fd)
        for name, (place, reason) in variants.items():
            with self.subTest(tail=name):
                self.fresh_disk()
                place(name)
                disk = q.common.sha(self.disk)
                maint = mock_maintenance(self)
                ev = q.Evidence(self.work / f'{name}-provision')
                with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(q.Stop, reason):
                    q.provision(a, self.rec, self.files, parts, ev, maint)
                self.assertEqual((maint.data_writes, maint.esp_writes, maint.boots), ([], [], 0))
                self.assertEqual(q.common.sha(maint.esp), self.rec['sha256'])
                self.assertFalse([event for event in events_of(ev.log) if event in MUTATIONS])
                result, out, events = self.offline_check(f'{name}-check')
                self.assertEqual(result.stderr[:5], 'STOP:', result.stderr)
                self.assertIn(reason, result.stderr)
                self.assertFalse((out / 'path-b-esp.img').exists())
                self.assertFalse([event for event in events if event in MUTATIONS])
                # The whole LUN 0 image is byte-identical after both refusals.
                self.assertEqual(q.common.sha(self.disk), disk)

    def tail_args(self, init_unformatted):
        """The parsed arguments of a live provisioning run, as argparse builds them."""
        return SimpleNamespace(esp=self.root / 'base.img', disk_guid=C.TEST_UUID, unit='pad1', serve_host='fixture',
                               firmware=self.fd, boot_timeout=0.005, commit_timeout=0.005, poll=0.001,
                               init_unformatted_tail=init_unformatted)

    def test_slot_header_magic_is_pinned_to_the_shared_header(self):
        header = (q.ROOT / 'package/include/PianoNvram.h').read_text()
        enum = re.search(r'PN_SLOT = (\d+), PN_REGION = (\d+)', header)
        self.assertEqual((q.SLOT, q.REGION * q.B, enum.groups()), (16384, 32768, ('16384', '32768')))
        self.assertEqual(q.SLOT_MAGIC, b'PNVRSLT1')
        # The refusal keys on the one header the codec writes and the codec requires.
        self.assertEqual(re.findall(r'PN_COPY\(slot, "([A-Z0-9]+)", 8\)', header), ['PNVRSLT1'])
        self.assertEqual(re.findall(r'PN_EQUAL\(slot, "([A-Z0-9]+)", 8\)', header), ['PNVRSLT1'])
        _, region, _ = q.build_slots(self.geometry(), self.rec, self.work)
        initial = region.read_bytes()
        self.assertEqual((len(initial), initial[:8], initial[q.SLOT:q.SLOT + 8]),
                         (q.REGION * q.B, q.SLOT_MAGIC, q.SLOT_MAGIC))

    def test_unformatted_tail_without_the_flag_is_refused_without_disk_mutation(self):
        raw = leftover()
        self.assertNotIn(q.SLOT_MAGIC, (raw[:8], raw[q.SLOT:q.SLOT + 8]))
        C.write_at(self.disk, C.NVRAM_FIRST, raw)
        disk = q.common.sha(self.disk)
        with self.assertRaisesRegex(q.Stop, 'no committed slot'):
            q.build_slots(self.geometry(), self.rec, self.work)
        self.assertEqual((self.work / 'nvram-before.bin').read_bytes(), raw)
        # The flag absent: provisioning and the offline CLI stop exactly as before.
        maint = mock_maintenance(self)
        ev = q.Evidence(self.work / 'default-provision')
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(q.Stop, 'no committed slot'):
            q.provision(self.tail_args(False), self.rec, self.files, q.compatible_esp(self.files, self.rec, self.fd),
                        ev, maint)
        self.assertEqual((maint.data_writes, maint.esp_writes, maint.boots), ([], [], 0))
        self.assertEqual(q.common.sha(maint.esp), self.rec['sha256'])
        self.assertFalse([event for event in events_of(ev.log) if event in MUTATIONS])
        result, out, events = self.offline_check('default-check')
        self.assertEqual(result.stderr[:5], 'STOP:')
        self.assertIn('no committed slot', result.stderr)
        self.assertFalse((out / 'path-b-esp.img').exists())
        self.assertFalse([event for event in events if event in MUTATIONS])
        self.assertEqual(q.common.sha(self.disk), disk)

    def test_init_unformatted_tail_refuses_any_slot_header_without_disk_mutation(self):
        parts = q.compatible_esp(self.files, self.rec, self.fd)

        def generation(number):
            return q.common.store_header_block(C.PAGES, self.rec['seed']['identity_sha256'], number,
                                               flags=q.common.SELF_CONTAINED, bound_lba=C.STORE_FIRST)

        pair = self.provisioned_pair('own-pair')
        C.write_at(self.disk, C.STORE_FIRST, generation(8))
        try:
            foreign = self.provisioned_pair('foreign-pair')
        finally:
            C.write_at(self.disk, C.STORE_FIRST, generation(7))
        raw = leftover()
        stale = bytearray(pair)
        for at in (0, q.SLOT):
            struct.pack_into('<I', stale, at + 8, 2)
        variants = {
            # Slot 0: a committed pair for another Data generation of this unit.
            'foreign-slot0': (foreign, 'no committed slot'),
            # Slot 1 alone: the same foreign pair.
            'foreign-slot1': (raw[:q.SLOT] + foreign[q.SLOT:], 'no committed slot'),
            # Slot 1 alone: this binding's own committed slot.
            'own-slot1': (raw[:q.SLOT] + pair[q.SLOT:], 'cannot reserve'),
            # Both slots open with the header and fail the version check.
            'bad-version': (bytes(stale), 'no committed slot'),
            # The bare header, then leftover bytes.
            'header-only-slot0': (q.SLOT_MAGIC + raw[8:], 'no committed slot'),
            'header-only-slot1': (raw[:q.SLOT] + q.SLOT_MAGIC + raw[q.SLOT + 8:], 'no committed slot'),
        }
        for name, (aperture, default) in variants.items():
            with self.subTest(tail=name):
                self.fresh_disk()
                C.write_at(self.disk, C.NVRAM_FIRST, aperture)
                disk = q.common.sha(self.disk)
                # Without the flag the run stops for exactly the reason it did before the flag existed.
                # With it, the slot header itself is the reason. Neither run reaches the media.
                for init_unformatted, reason in ((False, default), (True, HEADER_REFUSAL)):
                    maint = mock_maintenance(self)
                    ev = q.Evidence(self.work / f'{name}-{init_unformatted}')
                    with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(q.Stop, reason):
                        q.provision(self.tail_args(init_unformatted), self.rec, self.files, parts, ev, maint)
                    self.assertEqual((maint.data_writes, maint.esp_writes, maint.boots), ([], [], 0))
                    self.assertEqual(q.common.sha(maint.esp), self.rec['sha256'])
                    self.assertFalse([event for event in events_of(ev.log) if event in MUTATIONS])
                    self.assertEqual(C.read_at(self.disk, C.NVRAM_FIRST, q.REGION), aperture)
                self.assertEqual(q.common.sha(self.disk), disk)

    def test_init_unformatted_tail_refusal_saves_the_capture_and_spares_the_host_copy(self):
        raw = leftover()
        for name, aperture in (('slot0', q.SLOT_MAGIC + raw[8:]),
                               ('slot1', raw[:q.SLOT] + q.SLOT_MAGIC + raw[q.SLOT + 8:])):
            with self.subTest(header=name):
                C.write_at(self.disk, C.NVRAM_FIRST, aperture)
                out = self.work / f'refused-{name}'
                out.mkdir()
                with self.assertRaisesRegex(q.Stop, HEADER_REFUSAL):
                    q.build_slots(self.geometry(), self.rec, out, init_unformatted=True)
                # The exact bytes are saved for the operator; the temporary copy is
                # not zeroed and no binding or region is produced.
                self.assertEqual((out / 'nvram-before.bin').read_bytes(), aperture)
                self.assertEqual(C.read_at(out / 'lun0-metadata.sparse', C.NVRAM_FIRST, q.REGION), aperture)
                self.assertEqual(((out / 'nvram-binding.bin').exists(), (out / 'nvram-region.bin').exists()),
                                 (False, False))

    def test_init_unformatted_tail_provisions_and_completes_the_reboot_qualification(self):
        raw = leftover()
        C.write_at(self.disk, C.NVRAM_FIRST, raw)
        outside = sha_outside(self.disk, C.NVRAM_FIRST, q.REGION)
        a = self.tail_args(True)
        maint = mock_maintenance(self)
        ev = q.Evidence(self.work / 'init')
        with mock.patch.object(maint, 'write_blocks', wraps=maint.write_blocks) as write, \
                contextlib.redirect_stdout(io.StringIO()):
            binding = q.provision(a, self.rec, self.files, q.compatible_esp(self.files, self.rec, self.fd), ev, maint)
            fake = FakeBoot(binding)
            q.qualify(a, ev, fake, binding)
        region = (ev.path / 'nvram-region.bin').read_bytes()
        # One bounded write. Its before-image is the exact nvram-before.bin bytes.
        writes = [call.args for call in write.call_args_list if call.args[1] == 'sda36']
        self.assertEqual([(w[5], w[6], w[7]) for w in writes], [(C.NVRAM_FIRST - C.DATA_FIRST, raw, region)])
        self.assertEqual((ev.path / 'nvram-before.bin').read_bytes(), raw)
        self.assertEqual((maint.data_writes, maint.boots), ([C.NVRAM_FIRST], 1))
        events = [json.loads(line) for line in ev.log.read_text().splitlines()]
        names = [event['event'] for event in events]
        begun = [event for event in events if event['event'] == 'initializing eight unformatted tail blocks']
        self.assertEqual([(event['first_lba'], event['before_sha256']) for event in begun],
                         [(C.NVRAM_FIRST, q.digest(raw))])
        self.assertLess(names.index('initializing eight unformatted tail blocks'),
                        names.index('32 KiB provisioned and verified through partition and LUN 0'))
        self.assertNotIn('initializing eight zero blocks', names)
        self.assertEqual((events[-1]['event'].split(':')[0], events[-1]['bootsessionuuid_before'],
                          events[-1]['bootsessionuuid_after'], fake.boot), ('PASS', BOOT1, BOOT2, BOOT2))
        # The eight blocks hold this binding's pair and nothing else on LUN 0 changed.
        self.assertEqual(C.read_at(self.disk, C.NVRAM_FIRST, q.REGION), region)
        self.assertEqual((region[:8], region[q.SLOT:q.SLOT + 8]), (q.SLOT_MAGIC, q.SLOT_MAGIC))
        self.assertEqual(sha_outside(self.disk, C.NVRAM_FIRST, q.REGION), outside)
        # The eight blocks hold a Path B pair now, so the flag's premise is gone: a
        # repeat that still carries it is refused before any write.
        a.esp = ev.path / 'path-b-esp.img'
        rec = q.read_json(ev.path / 'path-b-esp.json')
        files = q.read_esp(a.esp, rec)
        parts = q.compatible_esp(files, rec, self.fd)
        refused = q.Evidence(self.work / 'refused')
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(q.Stop, HEADER_REFUSAL):
            q.provision(a, rec, files, parts, refused, maint)
        self.assertFalse([event for event in events_of(refused.log) if event in MUTATIONS])
        # Without it the repeat finds the committed pair and preserves it.
        a.init_unformatted_tail = False
        again = q.Evidence(self.work / 'again')
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(q.provision(a, rec, files, parts, again, maint), binding)
        self.assertIn('preserved existing committed Path B slots', events_of(again.log))
        self.assertEqual((maint.data_writes, maint.boots), ([C.NVRAM_FIRST], 2))
        self.assertEqual(C.read_at(self.disk, C.NVRAM_FIRST, q.REGION), region)

    def test_unformatted_write_guard_compares_the_live_tail_with_nvram_before(self):
        raw = leftover()
        maint = q.Maintenance('fixture')
        maint.disk = 'sda'
        layout = self.geometry()
        layout['captures'][layout['tail'], q.REGION] = raw
        scripts = []

        def command(args, timeout=120):
            words = shlex.split(args)
            self.assertEqual(words[:2], ['sh', '-c'])
            script = words[2]
            subprocess.run(['sh', '-n', '-c', script], check=True)
            scripts.append(script)
            return 'verified=1\n'

        with mock.patch.object(q.http.server, 'HTTPServer') as server, mock.patch.object(maint, 'tool') as transfer, \
                mock.patch.object(maint, 'run', side_effect=command):
            server.return_value.__enter__.return_value.server_port = 1234
            maint.write_blocks(layout, 'sda36', 36, C.DATA_FIRST, C.DATA_LAST - C.DATA_FIRST + 1,
                               C.NVRAM_FIRST - C.DATA_FIRST, raw, bytes([7]) * q.REGION * q.B, 'fixture')
        transfer.assert_called_once()
        script = scripts[0]
        wanted = q.digest(raw)
        # Until the only raw write, the partition node and LUN 0 must both still
        # hold nvram-before.bin. An all-zero before-image is never the gate.
        self.assertEqual(script.count(f'= {wanted} ]'), 2)
        self.assertIn(f'[ "$(h /dev/sda36 {C.NVRAM_FIRST - C.DATA_FIRST} 8)" = {wanted} ]', script)
        self.assertIn(f'[ "$(h /dev/sda {C.NVRAM_FIRST} 8)" = {wanted} ]', script)
        self.assertNotIn(q.digest(bytes(q.REGION * q.B)), script)

    def test_init_unformatted_tail_requires_provision_at_cli_validation(self):
        # The shell entry point forwards the flag, and the dispatcher answers before
        # it reads any input: --check and --qualify refuse it, and so does a command
        # line with no mode at all.
        shell = str(q.HERE / 'qualify-nvram-pathb.sh')
        env = dict(os.environ, PIANO_TEST_NO_REAL_DEVICE='1')
        modes = (('--check', '--record', str(self.record_file), '--firmware', str(self.fd)),
                 ('--qualify', '--unit', 'pad1'))
        for n, mode in enumerate(modes):
            with self.subTest(mode=mode[:1]):
                out = self.work / f'never-{n}'
                result = subprocess.run([shell, *mode, '--init-unformatted-tail', '--evidence', str(out)],
                                        capture_output=True, text=True, env=env)
                self.assertEqual((result.returncode, result.stdout, result.stderr),
                                 (1, '', 'STOP: --init-unformatted-tail requires --provision\n'))
                self.assertFalse(out.exists())
        out = self.work / 'never-mode'
        result = subprocess.run([shell, '--init-unformatted-tail', '--evidence', str(out)],
                                capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 2)
        self.assertIn('one of the arguments --check --provision --qualify is required', result.stderr)
        self.assertFalse(out.exists())

    def test_provision_admits_init_unformatted_tail_up_to_the_host_guard(self):
        def dispatch(args):
            err = io.StringIO()
            with mock.patch.object(sys, 'argv', [str(q.HERE / 'qualify_nvram_pathb.py'), *args]), \
                    mock.patch.dict(os.environ, PIANO_TEST_NO_REAL_DEVICE='1'), \
                    mock.patch.object(q, 'unit_lock', side_effect=AssertionError('no live phase may start')), \
                    mock.patch.object(q, 'Maintenance', side_effect=AssertionError('no live phase may start')), \
                    mock.patch.object(q, 'Runtime', side_effect=AssertionError('no live phase may start')), \
                    contextlib.redirect_stderr(err):
                code = q.main()
            return code, err.getvalue()

        out = self.work / 'guarded'
        code, err = dispatch(['--provision', '--init-unformatted-tail', '--unit', 'pad1', '--record',
                              str(self.record_file), '--firmware', str(self.fd), '--evidence', str(out)])
        # The pair passed argument validation and every offline check of the record,
        # the ESP and the firmware, and stopped at the guard that keeps host tests
        # off the units. No lock, evidence or maintenance session was touched.
        self.assertEqual((code, err), (1, 'STOP: host tests cannot run live phases\n'))
        self.assertFalse(out.exists())


class FakeBoot(q.Runtime):
    def __init__(self, binding, fault=None):
        self.binding = binding
        self.fault = fault
        self.boot = BOOT1
        self.memory = None
        self.saved = None
        self.early = None
        self.early_seq = 2
        self.seq = 2
        self.commands = []
        self.pending = False
        self.impostor = None  # one extra NUL-terminated row kept in the boot proxy

    def run(self, command):
        self.commands.append(command)
        if '|| exit 77; ' in command:
            prefix, command = command.split('|| exit 77; ', 1)
            assert self.boot in prefix
        if command == q.SESSION:
            return self.out(self.boot.upper() + '\n')
        if command == q.CHOSEN:
            raw = self.binding if self.fault != 'foreign' else bytes(96)
            chosen = {q.nvram_path_b.PROP: raw + struct.pack('<QQII', self.early_seq, 0, 17, 0)}
            if self.fault != 'without_proxy':
                rows = [KEY + b'=' + self.early.encode() + b'\0'] if self.early else []
                chosen['nvram-proxy-data'] = chrp_proxy(rows + ([self.impostor] if self.impostor else []))
            return self.out(plistlib.dumps([chosen]))
        if command == q.OPTIONS:
            return self.out('+-o options  <class IODTNVRAM, id 0x42>')
        if command == q.CONTROLLER:
            if self.pending:
                self.pending = False
                self.seq += 1
                if self.fault != 'unrelated_commit':
                    self.saved = self.memory
            receipt = struct.pack('<Q', self.seq) + (self.saved or '').encode()
            boot_receipt = struct.pack('<Q', self.early_seq) + (self.early or '').encode()
            return self.out(plistlib.dumps([{q.RECEIPT: receipt, q.BOOT_RECEIPT: boot_receipt,
                                            'PianoNvramCommittedSequence': self.seq,
                                            'PianoNvramLifetimeCharges': (self.seq - 2) * 4, 'PianoNvramBootAttempts': 1,
                                            'PianoNvramStatus': int(self.fault == 'degraded' and self.boot == BOOT2)}]))
        if command == f'{q.NVRAM} {q.KEY}':
            if self.memory is None:
                return self.out(b'', 1, b"nvram: Error getting variable - '" + KEY + b"': (iokit/common) data was not found")
            return self.out(f'{q.KEY}\t{self.memory}\n')
        if command.startswith(f'{q.NVRAM} {q.KEY}='):
            self.memory = command.split('=', 1)[1]
            return self.out()
        if command == f'{q.NVRAM} -s':
            if self.fault == 'session_guard':
                return self.out(code=77)
            self.pending = self.fault != 'failed_sync'
            return self.out(code=int(self.fault in ('busy', 'failed_sync')))
        if command == f'{q.NVRAM} -d {q.KEY}':
            self.memory = None
            return self.out()
        if command == '/sbin/shutdown -r now':
            if self.fault != 'same_session':
                self.boot = BOOT2
                self.memory = self.saved
                self.early = self.saved if self.fault != 'volatile_impostor' else None
                self.early_seq = self.seq
            return self.out(code=255)
        raise AssertionError(f'unexpected fixture command {command}')

    @staticmethod
    def out(content=b'', code=0, stderr=b''):
        return subprocess.CompletedProcess([], code, content.encode() if isinstance(content, str) else content, stderr)


class RuntimeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='qualify-nvram-runtime-')
        self.addCleanup(self.tmp.cleanup)
        self.work = Path(self.tmp.name)
        self.binding = q.nvram_path_b.MAGIC + b'x' * 88
        self.a = SimpleNamespace(boot_timeout=0.005, commit_timeout=0.005, poll=0.001)
        self.ev = q.Evidence(self.work / 'evidence')

    def run_fake(self, fault=None, prepare=None):
        self.fake = FakeBoot(self.binding, fault)
        if prepare:
            prepare(self.fake)
        with contextlib.redirect_stdout(io.StringIO()):
            q.qualify(self.a, self.ev, self.fake, self.binding)

    def test_exact_nonce_sequence_reboot_and_durable_delete(self):
        self.run_fake()
        events = [json.loads(line) for line in self.ev.log.read_text().splitlines()]
        self.assertTrue(events[-1]['event'].startswith('PASS'))
        self.assertEqual((events[-1]['bootsessionuuid_before'], events[-1]['bootsessionuuid_after']), (BOOT1, BOOT2))
        self.assertEqual(events[-1]['controller']['sequence'], 4)
        self.assertIsNone(self.fake.saved)

    def test_async_sync_requires_receipts_for_write_and_delete(self):
        self.run_fake('busy')
        events = [json.loads(line) for line in self.ev.log.read_text().splitlines()]
        self.assertEqual([e['sync_status'] for e in events if 'sync_status' in e], [1, 1])
        self.assertEqual(events[-1]['controller']['sequence'], 4)
        self.assertIsNone(self.fake.saved)

    def test_sync_error_without_receipt_stops_before_shutdown(self):
        with self.assertRaisesRegex(q.Stop, 'durable NVRAM receipt'):
            self.run_fake('failed_sync')
        self.assertFalse(any('shutdown -r' in command for command in self.fake.commands))

    def test_sync_session_guard_is_fatal(self):
        with self.assertRaisesRegex(q.Stop, 'sync request failed .*77'):
            self.run_fake('session_guard')
        self.assertFalse(any('shutdown -r' in command for command in self.fake.commands))

    def test_unrelated_commit_does_not_authorize_shutdown(self):
        with self.assertRaisesRegex(q.Stop, 'durable NVRAM receipt'):
            self.run_fake('unrelated_commit')
        self.assertFalse(any('shutdown -r' in command for command in self.fake.commands))

    def test_release_kernel_can_remove_the_proxy_property(self):
        self.run_fake('without_proxy')
        self.assertIn('"checked_early_proxy": false', self.ev.log.read_text())
        self.assertIsNone(self.fake.saved)

    def test_reconnect_to_same_session_does_not_delete(self):
        with self.assertRaisesRegex(q.Stop, 'different kern.bootsessionuuid'):
            self.run_fake('same_session')
        self.assertFalse(any(f'{q.NVRAM} -d {q.KEY}' in command for command in self.fake.commands))

    def test_runtime_key_alone_does_not_prove_early_restore(self):
        with self.assertRaisesRegex(q.Stop, 'did not restore the exact nonce'):
            self.run_fake('volatile_impostor')
        self.assertFalse(any(f'{q.NVRAM} -d {q.KEY}' in command for command in self.fake.commands))

    def test_bad_reboot_status_prevents_deletion(self):
        with self.assertRaisesRegex(q.Stop, 'did not restore'):
            self.run_fake('degraded')
        self.assertFalse(any(f'{q.NVRAM} -d {q.KEY}' in command for command in self.fake.commands))

    def test_foreign_binding_refuses_before_mutation(self):
        with self.assertRaisesRegex(q.Stop, 'another Data store'):
            self.run_fake('foreign')
        self.assertFalse(any(f'{q.KEY}=' in command for command in self.fake.commands))

    def test_existing_or_ambiguous_marker_refuses_before_any_mutation(self):
        cases = (('leftover-in-boot-proxy', {'early': 'leftover-nonce'}, 'already exists'),
                 ('leftover-at-runtime', {'memory': 'leftover-nonce'}, 'already exists'),
                 ('two-markers-in-boot-proxy', {'impostor': KEY + b'=one\0' + KEY + b'=two\0'},
                  'duplicate qualification marker'))
        for name, state, reason in cases:
            with self.subTest(marker=name):
                self.ev = q.Evidence(self.work / name)
                self.ev.mutation = self.work / name / 'in-progress'

                def prepare(fake, state=state):
                    for attribute, value in state.items():
                        setattr(fake, attribute, value)

                with self.assertRaisesRegex(q.Stop, reason):
                    self.run_fake(prepare=prepare)
                self.assertNotIn('ready to write nonce', events_of(self.ev.log))
                self.assertFalse(self.ev.mutation.exists())
                touched = [command for command in self.fake.commands
                           if f'{q.KEY}=' in command or f'-d {q.KEY}' in command or 'shutdown -r' in command]
                self.assertEqual(touched, [])

    def test_unaccepted_key_is_invisible_to_every_runtime_read(self):
        self.assertEqual(q.proxy_nonce(proxy(NONCE)), NONCE)
        for key in UNACCEPTED:
            with self.subTest(proxy=key):
                self.assertIsNone(q.proxy_nonce(chrp_proxy([key + b'=\tleftover\0', key + b'=again\0'])))
        runtime = q.Runtime.__new__(q.Runtime)
        for key in UNACCEPTED:
            with self.subTest(read=key):
                runtime.run = lambda command, key=key: FakeBoot.out(key + b'\t' + NONCE.encode() + b'\n')
                with self.assertRaisesRegex(q.Stop, 'unexpected output from nvram key read'):
                    runtime.marker()
        # "Not found" for another variable is not evidence that the marker is
        # absent. The kit matches the key as a substring of the reply, so a
        # longer name that contains it is outside this check.
        for key in (name for name in UNACCEPTED if KEY not in name):
            with self.subTest(missing=key):
                runtime.run = lambda command, key=key: FakeBoot.out(
                    b'', 1, b"nvram: Error getting variable - '" + key + b"': (iokit/common) data was not found")
                with self.assertRaisesRegex(q.Stop, f'nvram {q.KEY} read failed'):
                    runtime.marker()
        # A reply with a second line is not a value either.
        runtime.run = lambda command: FakeBoot.out(KEY + b'\t' + NONCE.encode() + b'\nextra\n')
        with self.assertRaisesRegex(q.Stop, 'unexpected output from nvram key read'):
            runtime.marker()
        # A leftover under another name neither stops qualification nor is named by it.
        self.run_fake(prepare=lambda fake: setattr(fake, 'impostor', IMPOSTORS[0] + b'=ad-hoc-leftover\0'))
        self.assertTrue(events_of(self.ev.log)[-1].startswith('PASS'))
        named = {found for command in self.fake.commands
                 for found in re.findall(r'(?i)piano-[a-z-]*qual[a-z-]*', command)}
        self.assertEqual(named, {q.KEY})

    def test_mkdir_lock_exclusion_release_and_failure_retention(self):
        with q.unit_lock('pad2', self.work) as owner:
            self.assertTrue(owner.is_file())
            with self.assertRaisesRegex(q.Stop, 'is held'), q.unit_lock('pad2', self.work):
                self.fail('second lock acquired')
            with q.unit_lock('pad1', self.work):
                pass
        self.assertFalse(owner.parent.exists())
        with self.assertRaises(q.Stop), q.unit_lock('pad2', self.work) as owner:
            owner.with_name('in-progress').write_text('fixture')
            raise q.Stop('simulated interruption after a write')
        self.assertTrue(owner.parent.is_dir())


class MarkerTests(unittest.TestCase):
    """Every tracked definition names the same qualification key and receipts."""
    DEFINITIONS = ('package/include/PianoNvram.h', 'tooling/persist/qualify_nvram_pathb.py', 'docs/nvram-path-b.md',
                   'tooling/kc/step36p4-fileset-features.json', 'tooling/firmware/build-fd.sh')
    SPELLINGS = r'piano-[A-Za-z0-9-]*qual[A-Za-z0-9-]*'

    def git(self, *args):
        return subprocess.run(['git', '-C', str(q.ROOT), *args], env=GIT_ENV, check=True, text=True, capture_output=True,
                              timeout=60).stdout

    def tracked_spellings(self):
        # This file names the rejected spellings, so it is not part of the census.
        return set(re.findall(self.SPELLINGS, self.git('grep', '-I', '-h', '-E', self.SPELLINGS, '--', '.',
                                                       ':(exclude)tooling/persist/test-qualify-nvram-pathb.py')))

    def test_tracked_files_share_one_key_spelling(self):
        header = (q.ROOT / 'package/include/PianoNvram.h').read_text()
        self.assertEqual(q.KEY, 'piano-nvram-qual')
        self.assertEqual(re.findall(r'#define PN_QUAL_KEY "([^"]+)"', header), [q.KEY])
        self.assertEqual(re.findall(r'#define PN_QUAL_PROPERTY "([^"]+)"', header), [q.RECEIPT])
        for name in self.DEFINITIONS:
            with self.subTest(path=name):
                self.assertIn(q.KEY, (q.ROOT / name).read_text())
        # The display qualification string is unrelated. No other spelling is tracked.
        found = self.tracked_spellings()
        self.assertIn(q.KEY, found)
        self.assertLessEqual(found, {q.KEY, 'piano-gpu-qualification-display'})

    def test_kc_and_controller_gates_name_the_key_and_both_receipts(self):
        features = json.loads((q.ROOT / 'tooling/kc/step36p4-fileset-features.json').read_text())
        gates = [feature['strings'] for feature in features.values() if 'strings' in feature]
        self.assertIn([q.nvram_path_b.PROP, q.KEY, q.BOOT_RECEIPT, q.RECEIPT], gates)
        controller = (q.ROOT / 'package/NativeUfs/NvramController.h').read_text()
        # The controller publishes through the shared macros, never a second literal.
        self.assertIn(f'"{q.BOOT_RECEIPT}"', controller)
        self.assertIn('setProperty (PN_QUAL_PROPERTY', controller)
        self.assertNotIn(f'"{q.RECEIPT}"', controller)


class UnformattedTailDocTests(unittest.TestCase):
    """The kit document states the flag's fail-closed contract beside the kit."""

    def test_unformatted_tail_contract_is_documented(self):
        doc = (q.ROOT / 'docs/nvram-path-b.md').read_text()
        kit = doc.split('## Installed step3.6.x qualification kit', 1)[1].split('## Fix-image gate', 1)[0]
        for text in ('`--init-unformatted-tail`', 'Add it to `--provision` only', 'refuses it at argument validation',
                     'It initializes an empty eight-block aperture or preserves the committed pair it finds.',
                     '`nvram-before.bin`', '`PNVRSLT1`', 'initializing eight unformatted tail blocks'):
            with self.subTest(text=text):
                self.assertIn(text, kit)


if __name__ == '__main__':
    unittest.main(verbosity=2)
