#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The driver files, sensor configuration and touch configuration read from the tablet's own Android partitions, on synthetic ones."""
import hashlib
import importlib.machinery
import importlib.util
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from local import LocalSerial  # noqa: E402
import sensors  # noqa: E402
import stock_firmware  # noqa: E402
import touch  # noqa: E402


def super_image(partitions):
    """The head of a super partition (liblp metadata v1) with {name: [(sectors, first)]}."""
    entries, extents = b'', b''
    for name, runs in partitions.items():
        entries += struct.pack('<36sIIII', name.encode(), 1, len(extents) // 24, len(runs), 0)
        extents += b''.join(struct.pack('<QIQI', count, 0, target, 0) for count, target in runs)
    header = struct.pack('<IHHI', stock_firmware.lpunpack.HEADER_MAGIC, 1, 0, 128).ljust(44, b'\0') + struct.pack('<I', len(entries + extents))
    header = bytearray(header.ljust(128, b'\0'))
    tables = entries + extents
    # At 80 stand the tables' digest and then, in v1, partitions, extents, groups: this reader takes them at 24.
    struct.pack_into('<6I', header, 24, 0, len(partitions), len(entries), len(extents) // 24, 0, 0)
    struct.pack_into('<I', header, 44, len(tables))
    image = bytearray(256 << 10)
    struct.pack_into('<II', image, 4096, stock_firmware.lpunpack.GEOMETRY_MAGIC_V1, 52)
    image[12288:12288 + len(header) + len(tables)] = bytes(header) + tables
    return bytes(image)


class Shell(LocalSerial):
    """The environment's shell over a scratch tree; a mount links the folder that stands for the file system."""

    def __init__(self, root):
        super().__init__(root)
        self.commands = []

    def run(self, command, timeout=600, quiet=False):
        self.commands.append(command)
        if command.startswith('mkdir -p '):
            partition = command.split(';')[0].rsplit('/', 1)[1]
            self.path(stock_firmware.MOUNTS).mkdir(parents=True, exist_ok=True)
            self.path(f'{stock_firmware.MOUNTS}/{partition}').symlink_to(self.root / 'files' / partition)
        elif command.startswith('umount '):
            self.path(command.split()[1].rstrip(';')).unlink()
        return ''


def row(name, path, data, pin=None, **more):
    return dict(pin=pin or name, name=name, path=path, bytes=len(data), sha256=hashlib.sha256(data).hexdigest(), **more)


class Android(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.shell = Shell(self.root)
        image = self.root / stock_firmware.SUPER.lstrip('/')
        image.parent.mkdir(parents=True)
        image.write_bytes(super_image({'odm_a': [(8, 2048)], 'odm_b': [], 'vendor_a': [(16, 4096), (4, 9000)]}))

    def put(self, name, data):
        path = self.root / 'files' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def known(self, gpu):
        return dict(id=gpu.decode(), short_name=gpu.decode(), files=[
            row('gpu.fw', 'vendor_a:/vendor/firmware/gpu.fw', gpu), row('amp.fsm', 'odm_a:/odm/firmware/amp.fsm', b'amp'),
            row('dsp.mbn', 'dsp_a:image/dsp.mbn', b'dsp'), row('zap.mbn', 'vendor_a:/vendor/firmware/zap.mbn', b'zap', informational=True)])

    def test_the_files_of_the_installed_android(self):
        self.put('vendor_a/firmware/gpu.fw', b'new')
        self.put('vendor_a/firmware/zap.mbn', b'ZAP')   # signed for this tablet: another digest, the same length
        self.put('odm_a/firmware/amp.fsm', b'amp')
        self.put('dsp_a/image/dsp.mbn', b'dsp')
        with mock.patch.object(stock_firmware, 'sets', lambda: [self.known(b'old'), self.known(b'new')]):
            with stock_firmware.stock(self.shell) as reader:
                known = stock_firmware.installed_set(reader)
                self.assertEqual(known['id'], 'new')
                digest = hashlib.sha256(b'amp').hexdigest()
                found = stock_firmware.collect(reader, known, ['piano/gpu.fw', 'zap.mbn', 'dsp.mbn'], {'audio/amp.fsm': digest})
                self.assertEqual(found, {'piano/gpu.fw': b'new', 'zap.mbn': b'ZAP', 'dsp.mbn': b'dsp', 'audio/amp.fsm': b'amp'})
                with self.assertRaisesRegex(ValueError, 'do not hold radio.bin'):
                    stock_firmware.collect(reader, known, ['gpu.fw', 'radio.bin'])
                self.put('vendor_a/firmware/gpu.fw', b'xxx')
                with self.assertRaisesRegex(ValueError, 'do not hold gpu.fw'):
                    stock_firmware.collect(reader, known, ['gpu.fw'])
        table = (self.root / 'run/stock/vendor_a.table').read_text()
        self.assertEqual(table, f'0 16 linear {stock_firmware.SUPER} 4096\n16 4 linear {stock_firmware.SUPER} 9000\n')
        created = [c for c in self.shell.commands if c.startswith('dmsetup')]
        self.assertTrue(created and all('--readonly' in c for c in created))
        self.assertTrue(all(c.index('dmsetup mknodes') < c.index('[ -e ') for c in created))   # nothing else makes the node: no udev
        self.assertTrue(all('-o ro' in part for c in self.shell.commands if 'mount -t' in c for part in c.split(';')[1].split('||')))
        self.assertEqual(list((self.root / 'run/stock').glob('*_a')), [])   # every mount is gone

    def test_an_unknown_android_is_refused_and_unmounted(self):
        self.put('vendor_a/firmware/gpu.fw', b'odd')
        with mock.patch.object(stock_firmware, 'sets', lambda: [self.known(b'old'), self.known(b'new')]):
            with self.assertRaisesRegex(ValueError, 'none this version knows'), stock_firmware.stock(self.shell) as reader:
                stock_firmware.installed_set(reader)
        self.assertIn('umount /run/stock/vendor_a', self.shell.commands[-2])
        self.assertIn('dmsetup remove stock-vendor_a', self.shell.commands[-1])

    def test_the_sets_of_this_repository_can_be_told_apart(self):
        class Reader:
            def __init__(self, known):
                self.rows = {r['path']: r for r in known['files'] if r.get('path')}

            def read(self, row):
                return self.rows[row['path']]
        for one in stock_firmware.sets():
            with mock.patch.object(stock_firmware, 'matches', lambda row, data: data is not None and row['sha256'] == data['sha256']):
                self.assertEqual(stock_firmware.installed_set(Reader(one))['id'], one['id'])

    def test_the_drivers_run_time_files_are_those_the_collection_pins(self):
        try:
            import assembly
        except ImportError as error:
            self.skipTest(str(error))
        pin = assembly.run_time_firmware.PIN
        kc, tree = self.root / 'kc', self.root / 'tree'
        kc.write_bytes(b'KC' + b'..'.join(
            pin.pack(assembly.run_time_firmware.MAGIC, name, len(data), private, hashlib.sha256(data).digest())
            for name, data, private in ((b'audio/amp.fsm', b'amp', 0), (b'PianoPower/mine.bin', b'mine', 1))))
        self.put('vendor_a/firmware/gpu.fw', b'gpu')
        self.put('odm_a/firmware/amp.fsm', b'amp')
        with stock_firmware.stock(self.shell) as reader:
            assembly.driver_files(kc, reader, self.known(b'gpu'), tree)
        found = {path.relative_to(tree).as_posix(): path.read_bytes() for path in tree.rglob('*') if path.is_file()}
        self.assertEqual(found, {assembly.run_time_firmware.ESP_DIR + '/audio/amp.fsm': b'amp'})   # a file of this unit alone stays the ESP's

    def test_the_environments_firmware_comes_from_android(self):
        loader = importlib.machinery.SourceFileLoader('stage_firmware', str(Path(__file__).resolve().parents[1] / 'stage-firmware'))
        tool = importlib.util.module_from_spec(importlib.util.spec_from_loader('stage_firmware', loader))
        loader.exec_module(tool)
        for partition, folder, _, names in tool.FILES:
            place = {'modem_a': 'modem_a/', 'odm_a': 'odm_a/'}[partition] + folder
            for name in ('adsp.mdt', 'adsp.b01', 'adsp_dtb.mbn') if isinstance(names, str) else names:
                if name not in (*tool.OPTIONAL, 'aux_ucode20.elf'):
                    self.put(f'{place}/{name}', name.encode())
        self.put('modem_a/image/cdsp.mdt', b'other')
        import struct
        mdt = bytearray(64 + 56 * 2)
        mdt[:6] = b'\x7fELF\x02\x01'
        struct.pack_into('<Q', mdt, 32, 64)
        struct.pack_into('<HH', mdt, 54, 56, 2)
        struct.pack_into('<II6Q', mdt, 64, 0, 0, 0, 0, 0, 0x100, 0x100, 0x1000)
        struct.pack_into('<II6Q', mdt, 64 + 56, 1, 0, 0x1000, 0, 0, 4, 4, 0x1000)
        self.put('modem_a/image/devauth.mdt', bytes(mdt))
        self.put('modem_a/image/devauth.b00', bytes(mdt))
        self.put('modem_a/image/devauth.b01', b'auth')
        kept = self.shell.path(tool.PLACE) / tool.WIFI / 'board.bin'
        kept.parent.mkdir(parents=True)
        kept.write_bytes(b'built in')
        with stock_firmware.stock(self.shell) as reader:
            self.assertEqual(tool.stage(self.shell, reader), ['modem_a:image/peach/aux_ucode20.elf'])
        place = self.shell.path(tool.PLACE)
        found = {path.relative_to(place).as_posix(): path.read_bytes() for path in place.rglob('*') if path.is_file()}
        self.assertEqual(found.pop(tool.WIFI + '/board.bin'), b'built in')
        self.assertEqual(found.pop(tool.WIFI + '/amss.bin'), b'amss20.bin')
        self.assertEqual(found.pop('nanosic/piano/MCU_Upgrade.bin'), b'MCU_Upgrade.bin')
        self.assertEqual({name.rsplit('/', 1)[1] for name in found if name.startswith('qcom/')}, {'adsp.mdt', 'adsp.b01', 'adsp_dtb.mbn'})
        self.assertEqual(len([name for name in found if name.startswith('novatek/')]), 2)
        mbn = self.shell.path(tool.DEVAUTH_TARGET).read_bytes()
        self.assertEqual(mbn[0x1000:0x1004], b'auth')

    def test_an_android_without_the_partition_says_so(self):
        with stock_firmware.stock(self.shell) as reader, self.assertRaisesRegex(ValueError, 'odm_b is not on this tablet'):
            reader.root('odm_b')

    def test_the_sensor_pack_is_made_from_this_tablets_files(self):
        self.put('vendor_a/etc/sensors/config/a.json', b'vendor')
        self.put('odm_a/etc/sensors/config/b.json', b'odm')
        stage = self.root / 'stage'
        (stage / 'registry').mkdir(parents=True)
        (stage / 'registry/cal').write_bytes(b'mine')
        with tarfile.open(stage / 'persist.tar', 'w') as tar:
            tar.add(stage / 'registry', './sensors/registry')
        report = 'SOC0 soc_id 618\nSOC0 revision 2.0\n' + ''.join(
            f'SOCINFO {k} {v}\n' for k, v in dict(hardware_platform=8, hardware_platform_subtype=0, platform_version=65536).items())
        seen = {}

        def generate(command, **kwargs):
            dump = Path(command[command.index('--dump') + 1])
            seen['soc0'] = (dump / 'soc0.txt').read_text()
            for path in dump.glob('*-*.tar'):
                with tarfile.open(path) as tar:
                    seen[path.name] = sorted(m.name for m in tar if m.isfile())
            out = Path(command[command.index('--out') + 1])
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(b'pack')
            return mock.Mock(returncode=0, stdout='made')
        with stock_firmware.stock(self.shell) as reader, mock.patch.object(sensors, 'OUT', self.root / 'out/sensors'), \
                mock.patch.object(sensors.subprocess, 'run', generate):
            pack = sensors.build(report, stage, reader)
        self.assertEqual(pack.read_bytes(), b'pack')
        self.assertFalse((self.root / 'out/sensors').exists())   # it held this tablet's calibration
        self.assertEqual(seen['soc0'], 'hw_platform=MTP\nplatform_subtype=Unknown\nplatform_subtype_id=0\nplatform_version=65536\n'
                                       'soc_id=618\nrevision=2.0\n')
        self.assertEqual(seen['persist-sensors.tar'], ['mnt/vendor/persist/sensors/registry/cal'])
        self.assertEqual(seen['vendor-etc-sensors.tar'], ['vendor/etc/sensors/config/a.json'])
        self.assertEqual(seen['odm-etc-sensors.tar'], ['odm/etc/sensors/config/b.json'])
        with self.assertRaisesRegex(ValueError, 'no SoC identity'):
            sensors.soc0('SOC0 soc_id 618\n')

    def test_the_touch_configuration_is_the_fitted_panels(self):
        node = self.root / 'sys/class/misc/nvt-thp-0'
        (node / 'device').mkdir(parents=True)
        (node / 'device/panel_vendor').write_text('csot\n')
        for panel in ('csot', 'boe'):
            self.put(f'odm_a/etc/thp/piano_nova_{panel}_thp_config.ini', panel.encode())
        with mock.patch.object(touch.subprocess, 'run') as run:
            touch.calibrate(self.shell, touch.controller(self.shell))
        command = run.call_args.args[0]
        self.assertEqual(Path(command[command.index('--input') + 1]).name, 'piano_nova_csot_thp_config.ini')
        self.assertEqual(command[command.index('--output') + 1], self.root / touch.CALIBRATION.lstrip('/'))


if __name__ == '__main__':
    unittest.main()
