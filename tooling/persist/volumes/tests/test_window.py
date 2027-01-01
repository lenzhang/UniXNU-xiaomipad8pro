# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Use actual checkpoints, allocation maps and relocation with a synthetic storage backend."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import sys
import tempfile
import unittest
from unittest.mock import call, patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[4]))
from tooling.adt import boot_args
from tooling.persist.volumes import apfs_vm, boot, build_volumes as build, direct, installation as inst, system_disk as sd
from tooling.persist.volumes.system_disk import memory_check
from tooling.persist.volumes.tests.checkpoint import container, tools, P


def record(main):
    result = []
    for i in range(4):
        apsb = main[40 + i*8]
        result.append(dict(index=i, role=struct.unpack_from('<H', apsb, 964)[0],
                           uuid=str(tools.uuid.UUID(bytes=apsb[240:256])).upper(),
                           group=str(tools.uuid.UUID(bytes=apsb[1008:1024])).upper()))
    return dict(main=dict(volumes=result))


class Layout(unittest.TestCase):
    def test_store_fills_its_partition(self):
        # layout_plan.py's 'sizes' policy: 64 GiB of partition, the pages that fit, seed_gib rounded down.
        pages = 16513543
        blocks = 1 + sd.bitmap_blocks(pages) + pages
        table = dict(entries=[dict(name='macos_data', first=1000, last=1000 + blocks - 1)], data_store_lba=1000,
                     seed_gib=pages // 262144, seed_pages=pages, window_blocks=blocks)
        self.assertEqual(inst.Window.layout(table), inst.Window('macos_data', 0, pages, 1000))
        whole = dict(table, seed_gib=24, window_blocks=1 + sd.bitmap_blocks(24 * 262144) + 24 * 262144)
        del whole['seed_pages']    # layout_pad2.py's older tables have whole GiB only
        self.assertEqual(inst.Window.layout(whole).pages, 24 * 262144)


class Files(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.esp = self.root/'esp'
        self.esp.mkdir()
        self.target = self.root/'partition'
        self.boot = self.root/'payload'
        self.boot.write_bytes(b'27.3.1')
        (self.esp/'boot').write_bytes(b'27.3')
        self.files = {'boot': self.boot}
        self.window = inst.Window('macos_data', 2*P, (24 << 30)//P, 12345)
        self.base = 1 + sd.bitmap_blocks(self.window.pages)
        self.main = sd.main_window()
        self.start = self.main + self.base
        self.marker = self.esp/inst.SCAN
        self.data = container('27.3')
        self.new = container('27.3.1')
        self.isc = container('isc', 'XHB')

    def populate(self):
        self.fd = os.open(self.target, os.O_RDWR | os.O_CREAT, 0o600)
        self.addCleanup(os.close, self.fd)
        os.pwrite(self.fd, b'before', 0)
        os.pwrite(self.fd, b'after', self.window.offset+self.window.size)
        present = set()
        for off, pages in [(self.main, self.data), (sd.MIB//P, self.isc)]:
            for b, data in pages.items():
                self.window.write(self.fd, self.base+off+b, data)
                present.add(off+b)
        direct.store_commit(self.window, self.fd, 0, present)
        self.marker.parent.mkdir(parents=True)
        self.marker.write_text(json.dumps(record(self.data)))

    def bundle(self, data):
        root = self.root / record(data)['main']['volumes'][0]['uuid']
        root.mkdir()
        image = sd.SparseWriter(root/'store.sparse', self.window.size//P)
        for b, page in sorted(data.items()):
            image.put(self.start+b, page)
        image.close()
        (root/'disk.json').write_text(json.dumps(dict(record(data), store=vars(self.window))))
        return root

    def state(self):
        installed = self.window.installed(self.fd)
        txn = tools.Transaction(installed.live)
        payloads = []
        for index, _, b, apsb in txn.volumes():
            volume = tools.Volume(txn.source, b, apsb, files=True)
            (first, count), = volume.file_extents()
            self.assertEqual(count, 1)
            payloads.append(hashlib.sha256(txn.source.read([first])[first]).digest())
        return installed, payloads

    def test_checkpoint_and_reverse(self):
        self.populate()
        old, hashes = self.state()
        self.assertEqual(old.free_runs(), [(self.start+128, 384)])
        self.assertEqual(old.set_aside([80*P, 90*P]), [(self.start+432, 80), (self.start+342, 90)])
        self.assertIsNone(old.set_aside([385*P]))
        plan = self.window.update(self.target, self.bundle(self.new), self.esp, self.files, 'unused')
        self.assertEqual(plan['xid'], (1, 2))
        self.assertEqual(plan['data_blocks'], 2)
        self.assertEqual(self.state()[1], [hashlib.sha256(self.new[46]).digest(), hashes[1],
                                           hashlib.sha256(self.new[62]).digest(), hashes[3]])
        self.boot.write_bytes(b'27.3')
        self.window.update(self.target, self.bundle(self.data), self.esp, self.files, 'unused')
        self.assertEqual(self.state()[1], hashes)
        self.assertEqual(os.pread(self.fd, 6, 0), b'before')
        self.assertEqual(os.pread(self.fd, 5, self.window.offset+self.window.size), b'after')

    def test_cut(self):
        self.populate()
        old, hashes = self.state()
        real = inst.Window.write
        def stop(w, fd, block, data):
            if block == self.start + self.cut:
                raise InterruptedError
            real(w, fd, block, data)
        with patch.object(inst.Window, 'write', stop), self.assertRaises(InterruptedError):
            self.window.update(self.target, self.bundle(self.new), self.esp, self.files, 'unused')
        now, actual = self.state()
        self.assertEqual(actual[1::2], hashes[1::2])
        self.assertEqual(inst.resume(self.esp, now), self.cut == 0)
        self.assertEqual(now.xid, 2 if self.cut == 0 else 1)
        self.assertEqual((self.esp/'boot').read_bytes(), b'27.3.1' if self.cut == 0 else b'27.3')
        self.assertEqual(actual[0] == hashes[0], self.cut != 0)
        self.assertEqual(actual[2] == hashes[2], self.cut != 0)

    cut = 4  # synthetic NXSB at descriptor block 4

    def test_cut_after_commit(self):
        self.cut = 0
        self.test_cut()

    def test_inconsistent_space_and_shortage(self):
        self.data[22] = bytes(P)
        self.populate()
        with self.assertRaisesRegex(ValueError, 'bitmap'):
            self.window.installed(self.fd).free_runs()
        self.assertEqual(self.window.installed(self.fd).xid, 1)

    def test_metadata_readback(self):
        self.populate()
        real = inst.Window.write
        def damaged(w, fd, block, data):
            real(w, fd, block, bytes(P) if block == self.start+128 else data)
        with patch.object(inst.Window, 'write', damaged), self.assertRaisesRegex(OSError, 'readback'):
            self.window.update(self.target, self.bundle(self.new), self.esp, self.files, 'unused')
        self.assertEqual(self.window.installed(self.fd).xid, 1)

    def test_complete_isc(self):
        self.isc = container('isc', 'XH')
        self.populate()
        source = container('temporary', 'B')
        class Read:
            def read(self, nums):
                return {n: source.get(n, bytes(P)) for n in nums}
            def data(self, start, count):
                return b''.join(self.read(range(start, start+count)).values())
        volume = tools.Volume(Read(), 40, source[40], files=True)
        with patch.object(sd, 'volume_tools', return_value=tools), patch.object(tools, 'empty_volume', return_value=volume):
            update = self.window.installed(self.fd).complete_isc(None, build.UUID)
            self.window.publish(self.fd, update)
            self.assertIsNone(self.window.installed(self.fd).complete_isc(None, build.UUID))
        txn = tools.Transaction(self.window.installed(self.fd).store.window(sd.MIB//P))
        self.assertEqual({r for r, u in sd.volumes_of(txn, tools).values()}, {0x100, 0x140, 0x10})

    def test_sparse_read_ahead_and_bound_header_last(self):
        w = inst.Window('macos_data', P, 256, 98765)
        disk = self.root/'bytes'
        with disk.open('wb') as f:
            f.write(bytes(P) + b'a'*P)
            f.seek(12*P)
            f.write(b'b'*P)
            f.truncate(256*P)
        with disk.open('rb', buffering=128*1024) as f:
            f.read(1)
            pos = os.lseek(f.fileno(), 0, os.SEEK_CUR)
            list(sd.data_ranges(f, 256*P))
            self.assertEqual(os.lseek(f.fileno(), 0, os.SEEK_CUR), pos)
        pages, present, digest = sd.store_image(disk, self.root/'store.sparse', w.size, w.bound_lba)
        sd.store_header_image(self.root/'header.sparse', w.size, pages, present, w.bound_lba)
        image = sd.StoreImage(self.root/'store.sparse', pages)
        self.addCleanup(image.handle.close)
        self.assertEqual(image.pages(0, 256), disk.read_bytes())
        (self.root/'disk.json').write_text(json.dumps(dict(store=vars(w), header_bitmap_sha256=digest)))
        self.target.write_bytes(b'K'*(w.size+2*P))
        with self.target.open('r+b') as f:
            w.install(f.fileno(), self.root)
            store = sd.Store(lambda blocks: w.read(f.fileno(), blocks), pages)
            self.assertEqual(store.bound_lba, w.bound_lba)
            self.assertEqual(b''.join(store.window(0).read(range(256)).values()), disk.read_bytes())
        self.assertEqual(self.target.read_bytes()[-P:], b'K'*P)

    def test_direct_beside(self):
        self.beside([])

    def test_direct_beside_makes_the_volumes_again_after_wrong_data(self):
        self.beside([apfs_vm.Failed('Data'), SystemExit('checksum mismatch')])

    def beside(self, failures):
        attempts, fetched = 1 + len(failures), []
        # Shrink the two scratch runs and inner GPT prefix for this tiny allocation map.
        with patch.object(sd, 'main_window', return_value=1), patch.multiple(direct, BESIDE=96*P, SCRATCH=80*P):
            # Keep the live main container separate from the ISC at page 256.
            self.main, self.start = 1, self.base+1
            self.populate()
            old, hashes = self.state()
            runs = old.set_aside([96*P, 80*P])
            downloads = self.root/'scratch'
            def source(path, first, size, **kwargs):
                self.assertEqual((first, size), (self.window.position(runs[0][0], 96*P), 96*P))
                return first
            def make(disk, size, grown, tmp, *unused):
                self.assertIsNone(grown)
                if failures:
                    raise failures.pop()
                for i, block in self.new.items():
                    os.pwrite(self.fd, block, disk+(1+i)*P)
                return record(self.new)
            @contextmanager
            def scratch(path, start, size, directory, key):
                self.assertEqual(start, self.window.position(runs[1][0], size))
                self.assertEqual(key['checkpoint'], old.xid)
                yield
            def prepare(tools, disk, rec, seed):
                self.assertEqual(struct.unpack_from('<Q', seed.read_bytes(), 16)[0], self.window.pages*P)
                return self.files
            with patch.object(direct, 'scratch_filesystem', scratch), patch.object(direct, 'zero') as zero, \
                    patch.object(direct, 'loop', source), patch.object(direct, 'detach') as detach, \
                    patch.object(direct, 'make_system', make), patch.object(build, 'from_storage'), \
                    patch.object(memory_check, 'doubtful', bool(failures)), patch.object(memory_check, 'repairing', lambda: None):
                plan = direct.assemble_beside(self.target, self.window, downloads, '27.3.1', 'apfs', self.root,
                                              None, {}, prepare, self.esp, fetch=fetched.append)
            self.assertEqual(fetched, [downloads])
            self.assertEqual(zero.call_args_list, [call(self.target, self.window.position(runs[0][0], 96*P), 96*P, None)] * attempts)
            detach.assert_called_once()
            self.assertEqual(plan['xid'], (1, 2))
            self.assertEqual(self.state()[1][1::2], hashes[1::2])
            self.assertEqual((self.esp/'boot').read_bytes(), b'27.3.1')

    def test_direct_plain_members(self):
        os_image = self.root/'os'
        os_image.write_bytes(b'A'*P)
        images = {'OS': os_image, 'Cryptex1,SystemOS': self.root/'os-cry', 'Cryptex1,AppOS': self.root/'app'}
        self.target.write_bytes(b'B'*P*3)
        deliver = direct.plain_members(images)
        with self.assertRaises(ValueError):
            deliver(self.root, self.target, P, P-1)
        self.assertEqual(self.target.read_bytes(), b'B'*P*3)
        self.assertEqual(deliver(self.root, self.target, P, P), dict(images, OS=None))
        self.assertEqual(self.target.read_bytes(), b'B'*P+b'A'*P+b'B'*P)

    def test_direct_install(self):
        w = inst.Window('macos_data', P, (48 << 30)//P, 12345)
        with self.target.open('wb') as out:
            out.truncate(w.offset+w.size)
        downloads = self.root/'scratch'
        begin = w.offset+(1+sd.bitmap_blocks(w.pages))*P
        received = []
        def members(directory, disk, offset, length):
            received.append((offset, length))
            return {'OS': None}
        def prepare(tools, disk, rec, seed):
            with self.target.open('rb') as src:
                self.assertEqual(os.pread(src.fileno(), 8, w.offset), bytes(8))
            self.assertEqual(rec['boot']['boot-uuid'], build.UUID['Data'])
        @contextmanager
        def scratch(path, start, size, directory, key):
            self.assertEqual((start, size), (begin+(24 << 30), 24 << 30))
            yield
        with patch.object(direct, 'scratch_filesystem', scratch), patch.object(direct, 'zero') as zero, \
                patch.object(direct, 'loop', return_value='loop') as loop, patch.object(direct, 'detach') as detach, \
                patch.object(sd, 'finish', return_value={w.pages-1}), patch.object(build, 'check'), patch.object(build, 'from_storage'), \
                patch.object(sd, 'volumes', return_value=record(self.new)), patch.object(build, 'system') as system:
            direct.assemble(self.target, w, downloads, '27.3.1', 'apfs', self.root, members, {}, prepare)
            zero.assert_called_once_with(self.target, begin, 24 << 30, None)
            loop.assert_called_once_with(self.target, begin, w.pages*P)
            detach.assert_called_once_with('loop')
            self.assertEqual(received, [(self.main*P, system.call_args.kwargs['grown'])])
            with self.target.open('rb') as source:
                store = sd.Store(lambda blocks: w.read(source.fileno(), blocks), w.pages)
                self.assertTrue(store.has(w.pages-1))
                self.assertFalse(store.has(w.pages//2))
            with self.assertRaisesRegex(ValueError, '24 GiB'):
                direct.assemble(self.target, self.window, downloads, 'old', 'apfs', self.root, members, {}, prepare)
            zero.assert_called_once()

    def test_wrong_data_makes_the_volumes_again_and_downloads_nothing(self):
        w = inst.Window('macos_data', P, (48 << 30)//P, 12345)
        with self.target.open('wb') as out:
            out.truncate(w.offset+w.size)
        done = []
        def system(tools, disk, size, image, recipe, tmp, grown):
            done.append('system')
            if done.count('system') < 3:
                raise apfs_vm.Failed('Data')
        @contextmanager
        def scratch(*args):
            yield
            done.append('downloads gone')
        for doubtful in (False, True):
            done.clear()
            with patch.object(direct, 'scratch_filesystem', scratch), patch.object(direct, 'loop', return_value='loop'), \
                    patch.object(direct, 'zero', lambda *args: done.append('zero')), patch.object(direct, 'detach'), \
                    patch.object(sd, 'finish', return_value={w.pages-1}), patch.object(sd, 'volumes', return_value=record(self.new)), \
                    patch.object(build, 'from_storage', lambda disk: done.append('flush')), patch.object(build, 'check'), \
                    patch.object(build, 'system', system), patch.object(memory_check, 'doubtful', doubtful), \
                    patch.object(memory_check, 'repairing', lambda: None):
                def install():
                    direct.assemble(self.target, w, self.root/'scratch', '27.3.1', 'apfs', self.root,
                                    lambda *args: done.append('members') or {'OS': None}, {}, lambda *args: done.append('boot files'),
                                    fetch=lambda directory: done.append('fetch'))
                attempt = ['flush', 'zero', 'members', 'system']
                if doubtful:
                    install()
                    self.assertEqual(done, ['fetch', *attempt*3, 'downloads gone', 'boot files'])
                else:
                    with self.assertRaises(apfs_vm.Failed):
                        install()
                    self.assertEqual(done, ['fetch', *attempt])

    def test_a_doubtful_disk_is_checked_while_the_downloads_are_there(self):
        layout = {'isc': dict(offset=1, size=2), 'main': dict(offset=5, size=30)}
        for doubtful in (False, True):
            with patch.object(sd, 'assemble', return_value=layout), patch.object(build, 'cryptexes'), \
                    patch.object(build, 'stage_data', side_effect=[apfs_vm.Failed('Data')] * doubtful + [None]) as data, \
                    patch.object(build, 'check') as check, patch.object(memory_check, 'doubtful', doubtful), \
                    patch.object(memory_check, 'repairing', lambda: None):
                tools = apfs_vm.Local(self.root, 'module', self.root)
                self.assertEqual(build.system(tools, self.target, 24 << 30, lambda c: c, {}, grown=25), layout)
            self.assertEqual(data.call_count, 1 + doubtful)
            self.assertEqual([call.args for call in check.call_args_list],
                             [(tools, self.target, dict(layout, main=dict(offset=5, size=25)))] * doubtful)

    def test_apfsck_looks_twice_before_a_disk_is_wrong(self):
        layout, tools = {'isc': dict(offset=1, size=2), 'main': dict(offset=5, size=30)}, apfs_vm.Local(self.root, 'module', self.root)
        for outcomes, looks in (('0', 1), ('10', 2), ('110', 2)):
            left, seen = iter(outcomes), []
            def job(*args, **kw):
                seen.append(storage.call_count)
                return f'apfsck isc: 0\napfsck main: {next(left)}\n'
            memory_check.begin(lambda test: None)
            self.addCleanup(memory_check.waiting.clear)
            self.addCleanup(memory_check.begin, None)
            with patch.object(build, 'job', job), patch.object(build, 'from_storage') as storage:
                if outcomes == '110':
                    with self.assertRaisesRegex(ValueError, r'\(APFS\)'):
                        build.check(tools, self.target, layout)
                else:
                    build.check(tools, self.target, layout)
            self.assertEqual(seen, list(range(1, looks+1)))

    def test_a_relocated_page_that_reads_back_wrong_is_written_again(self):
        self.populate()
        real, spoilt = inst.Window.write, []
        def lost(w, fd, block, data):
            """The first write of each page does not arrive."""
            real(w, fd, block, data if block in spoilt else b'old'.ljust(len(data), b'?'))
            spoilt.append(block)
        with patch.object(inst.Window, 'write', lost), patch.object(memory_check, 'doubtful', True), \
                patch.object(memory_check, 'repairing', lambda: None):
            self.window.update(self.target, self.bundle(self.new), self.esp, self.files, 'unused')
        self.assertLessEqual({spoilt.count(block) for block in spoilt}, {2, 3})   # a new superblock's place is made blank before
        self.assertEqual(self.window.installed(self.fd).xid, 2)
        self.assertEqual((self.esp/'boot').read_bytes(), b'27.3.1')

    def test_same_uuid_new_code(self):
        self.populate()
        root = self.bundle(self.data)
        scan = root/'disk.json'
        scan.write_text(json.dumps(dict(json.loads(scan.read_text()), root_code_sha256='changed')))
        real = inst.Window.write
        def stop(w, fd, block, data):
            if block == self.start + self.cut:
                raise InterruptedError
            real(w, fd, block, data)
        with patch.object(inst.Window, 'write', stop), self.assertRaises(InterruptedError):
            self.window.update(self.target, root, self.esp, self.files, 'unused')
        self.assertFalse(inst.resume(self.esp, self.window.installed(self.fd)))
        self.assertEqual((self.esp/'boot').read_bytes(), b'27.3')
        self.assertEqual(self.window.update(self.target, root, self.esp, self.files, 'unused')['xid'], (1, 2))
        self.assertIsNone(self.window.update(self.target, root, self.esp, self.files, 'unused'))
        self.assertEqual(self.window.installed(self.fd).xid, 2)

    def test_staging_failure(self):
        self.populate()
        with patch.object(inst.json, 'dump', side_effect=InterruptedError), self.assertRaises(InterruptedError):
            self.window.update(self.target, self.bundle(self.new), self.esp, self.files, 'unused')
        self.assertFalse(inst.resume(self.esp, self.window.installed(self.fd)))
        self.assertEqual(self.window.installed(self.fd).xid, 1)
        self.assertEqual((self.esp/'boot').read_bytes(), b'27.3')

    def test_offline_group_and_gpt_on_file(self):
        # Only the formatter and grow operation need stand-ins. Write the actual checkpoint and both tables.
        os_path = self.root/'os'
        def write_container(path, pages):
            with path.open('wb') as out:
                out.truncate(512*P)
                for i, data in pages.items():
                    os.pwrite(out.fileno(), data, i*P)
        single = container('original', 'S')
        apsb = bytearray(single[40])
        apsb[1008:1024] = bytes(16)
        single[40] = tools.seal(apsb)
        write_container(os_path, single)
        def isc(t, mkapfs, path, ids):
            write_container(path, self.isc)
        def empty(path, name, sensitive, identity):
            pages = container('mock', {'Data':'D', 'Preboot':'B', 'VM':'V'}[name])
            class Read:
                def read(self, nums):
                    return {n: pages.get(n, bytes(P)) for n in nums}
                def data(self, start, count):
                    return b''.join(self.read(range(start, start+count)).values())
            return tools.Volume(Read(), 40, pages[40], files=True)
        size = 24 << 30
        with patch.object(sd, 'volume_tools', return_value=tools), patch.object(sd, 'isc_container', isc), \
                patch.object(tools, 'empty_volume', empty), patch.object(tools.grow, 'grow_container'):
            layout = sd.assemble(os_path, self.target, size, build.UUID, 'unused')
        self.assertEqual(build.boot_properties(layout)['boot-uuid'], build.UUID['Data'])
        self.assertEqual([v['role'] for v in layout['main']['volumes']], [tools.ROLES[r] for r in 'SDBV'])
        with self.target.open('rb') as src:
            for offset, data in sd.gpt(size):
                self.assertEqual(os.pread(src.fileno(), len(data), offset), data)

    def test_bad_esp_readback_precedes_checkpoint(self):
        self.populate()
        with patch.object(shutil, 'copyfileobj', side_effect=lambda src, out, size: out.write(b'bad')), \
                self.assertRaisesRegex(ValueError, 'keeps returning wrong data'):
            self.window.update(self.target, self.bundle(self.new), self.esp, self.files, 'unused')
        self.assertEqual(self.state()[0].xid, 1)

    def test_pair_gpt(self):
        size = 24 << 30
        parts = dict(sd.gpt(size))
        table = parts[2*512]
        self.assertEqual(table, parts[size-33*512])
        for at in [512, size-512]:
            header = bytearray(parts[at])
            crc, = struct.unpack_from('<I', header, 16)
            struct.pack_into('<I', header, 16, 0)
            self.assertEqual(zlib.crc32(header[:92]), crc)
            self.assertEqual(struct.unpack_from('<I', header, 88)[0], zlib.crc32(table))
            self.assertEqual(struct.unpack_from('<QQ', header, 24), (at//512, (size-at)//512))
        self.assertEqual(sd.gpt_pages(size, size-sd.MIB)[size//P-1][-512:], parts[size-512])

    def test_packed_piano_seed(self):
        packed = self.root/'seed'
        packed.write_bytes(struct.pack('<8sIIQQQQ', b'DBRDISK1', 1, P, 8*P, 1, 2*P, P) + b'X'*P)
        seen = []
        def capture(tools, name, script, disks, log, **kw):
            if name == 'Data':
                self.assertIn('org.unixnu.piano.data-template.plist', script)
                self.assertFalse(disks[-1][1])
                seen.append(Path(disks[-1][0]).read_bytes())
        with patch.object(apfs_vm, 'job', capture), patch.object(build, 'from_storage') as storage:
            build.stage_data(None, (self.target, P, 8*P), None, self.root, {'data_seed': packed})
        self.assertEqual(seen, [bytes(2*P)+b'X'*P+bytes(5*P)])
        storage.assert_called_once_with(self.target)   # before what was written is compared
        self.assertEqual(packed.read_bytes()[:8], b'DBRDISK1')

    def test_placement_and_boot(self):
        backend = apfs_vm.Local(self.root, 'module', self.root)
        jobs = []
        def collect(tools, name, script, disks, log, **kw):
            jobs.append((name, script, disks, kw))
            log.write_text('')
        layout = record(self.new)
        self.target.touch()
        with patch.object(apfs_vm, 'job', collect), patch.object(sd, 'assemble', return_value={'main': dict(offset=5, size=30)}):
            build.system(backend, self.target, 24 << 30, lambda c: None if c=='OS' else c, {}, grown=25)
        self.assertIn('readwrite,vol=2', jobs[0][1])
        self.assertIn('Cryptexes/App', jobs[0][1])
        self.assertIn('Cryptexes/OS', jobs[0][1])
        self.assertIn('ro,vol=2', jobs[1][1])   # the copy, compared
        self.assertIn('readwrite,vol=1', jobs[2][1])
        self.assertIn('ro,vol=0', jobs[2][1])
        self.assertEqual([job[3]['ranges'] for job in jobs[:3]], [{0: (5, 25)}] * 3)
        self.assertEqual(build.boot_properties(layout)['boot-uuid'], build.UUID['Data'])

    def test_daily_boot_arguments_and_fit(self):
        args = boot.arguments(inst.Window('macos_data', 0, 33816576, 90472434))
        names = {boot_args.name_of(w) for w in args}
        for absent in ('-v', 'piano-reset-after', 'piano-reset-to',
                       'union-hide-lower', 'droidvm-utc', 'native-ufs-root-part', 'piano-dpu-dyn-refresh'):
            self.assertNotIn(absent, names)
        self.assertNotIn('piano-cpuidle=1', args)
        for present in ('validation_disables=0x800', 'amfi_unrestrict_task_for_pid=1',
                        '-apfs_shared_datavolume', 'sheng-gpu-addon=1',
                        'panic_on_crash_disabled=1', 'acm_fastsim=1', 'cs-native4k-skip=1',
                        'piano-boot-guard=180', 'piano-cpuidle=0', 'piano-cpuidle-period=0',
                        'piano-rtc=1', 'piano-gpu-daily=1', 'piano-gpu-dcvs-max=1100',
                        'piano-sleep=1', 'piano-sleep-state=3', 'piano-cdsp=1', 'piano-fastrpc=1',
                        'native-ufs-pool-only=1', 'data-persist=2',
                        'data-store-part=macos_data', 'data-store-lba=90472434', 'sheng-smp=1', 'smp=1'):
            self.assertIn(present, args)
        version = 'piano-version=1.0.0-rc-deadbeef'
        userland = 'piano-userland=' + 'a' * 64
        line, tail = boot_args.fit([version, userland, *args], 'macos')
        line_text = ' '.join(line)
        tail_text = ' '.join(tail)
        self.assertLessEqual(len(line_text.encode()), 999)
        self.assertLess(len(line_text.encode()) + 1 + len(tail_text.encode()), 4095)
        self.assertIn(version, line)
        self.assertIn(userland, line)
        self.assertIn('validation_disables=0x800', line)
        self.assertIn('amfi_unrestrict_task_for_pid=1', line)
        self.assertNotIn(version, tail)
        self.assertNotIn(userland, tail)


if __name__ == '__main__':
    unittest.main()
