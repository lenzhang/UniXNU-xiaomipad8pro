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


def thp_configuration(vendor):
    """A made-up file in the form of the vendor's, with the profiles of two pens: no number in it is a real panel's."""
    nodes = [(r, c) for r in range(40) for c in range(60)]
    parts = dict(
        project_infor=dict(project_vendor_id=vendor, super_resolution=100, normal_super_resolution=10),
        hw=dict(hal_row_num=40, hal_col_num=60, hal_node_num=2400, display_x_resolution=2136, display_y_resolution=3200, x_flip=0, y_flip=0,
                xy_flip=0),
        edge=dict(cfg_lcd_base_edge=270, **{f'cfg_lcd_{side}_edge': 60 for side in ('x_l', 'x_r', 'y_u', 'y_d')},
                  **{f'cfg_k_{side}_edge': 435 for side in ('x_l', 'x_r', 'y_u', 'y_d')}),
        mapping=dict(default_mapping_x=[27 + 53 * r for r, c in nodes], default_mapping_y=[25 + 53 * c for r, c in nodes]),
        stylus=dict(stylus_en=1, stylus_num_col1=12, stylus_num_row1=40, stylus_num_col2=60, stylus_num_row2=8, stylus_vendor_id=3,
                    stylus_2_vendor_id=1, stylus_coor_diff=[0, 1, 2, 3, 4, 5], stylus_2_coor_diff=[0, 2, 4, 6, 8, 10],
                    stylus_angle=[0, 10, 20, 30, 40, 50], stylus_tilt_calibration_en=1, stylus_tilt_calibration_thd=10,
                    stylus_tilt_calibration_rate=7, stylus_2_tilt_calibration_rate=11, stylus_tip_slope_rx=9, stylus_tip_slope_tx=9,
                    **{f'stylus_{key}': 5 for key in (
                        'rx_l_edge_param', 'rx_r_edge_param', 'tx_l_edge_param', 'tx_r_edge_param', 'limit_rx_start', 'limit_rx_end',
                        'limit_tx_start', 'limit_tx_end', 'up_threshold', 'ring_threshold', 'kalman_q_div_min', 'kalman_q_div_max',
                        'kalman_lamda_div_min', 'kalman_lamda_div_max', 'first_jitter_lock_dis', 'stable_jitter_lock_dis',
                        'move_jitter_lock_dis')}))
    text = ''
    for name, values in parts.items():
        text += name + '\n'
        for key, value in values.items():
            text += f'{key}={{{",".join(map(str, value))}}}\n' if isinstance(value, list) else f'{key}={value}\n'
    return text.encode()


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


def made_up_entries(count):
    """COUNT (seed, key) of made-up bytes."""
    return [tuple(hashlib.sha256(f'made-up {part} {i}'.encode()).digest()[:size] for part, size in (('seed', 16), ('key', 32)))
            for i in range(count)]


def batterysecret_elf(entries, *, others=3, gear=True, table=None, seeds_taken=True, keys_taken=True, pairs=False, adrp=False):
    """A 64-bit ELF laid out as OS3.0.303's batterysecret: .data is flags, OTHERS 32-byte secrets that are no MiPPS keys, the seeds, the
    keys, the (command, timeout-ms) handshake table; .text takes the address of each. pairs: seed and key in turn instead.
    table: the handshake pairs (default an OS3 opening; pass an OS4 one starting (254, 500) to cover the raised ceiling)."""
    base, code_at = 0x10000, 0x4000
    data = bytes([0xff] * 8 + [0x00] * 16)
    at = []
    for i in range(others):
        at.append(len(data))
        data += hashlib.sha256(f'other {i}'.encode()).digest()
    at += [len(data)] * seeds_taken
    data += b''.join(s + k for s, k in entries) if pairs else b''.join(s for s, _ in entries)
    if not pairs:
        at += [len(data)] * keys_taken
        data += b''.join(k for _, k in entries)
    at.append(len(data))
    gears = table if table is not None else ((1, 500), (3, 1000), (4, 1500), (5, 2500), (6, 1000))
    data += b''.join(struct.pack('<II', *pair) for pair in gears) if gear else bytes(40)
    code = b''
    for where in at:
        pc, target = code_at + len(code), base + where
        value = (target >> 12) - (pc >> 12) if adrp else target - pc
        code += struct.pack('<I', adrp << 31 | 1 << 28 | (value & 3) << 29 | (value >> 2 & 0x7ffff) << 5)
        code += struct.pack('<I', 0x91000000 | (target & 0xfff) << 10 if adrp else 0xd503201f)
    strings = b'\0.data\0.text\0.shstrtab\0'
    blobs = (data, code, strings)
    offsets = [64, 64 + len(data), 64 + len(data) + len(code)]
    rows = [(0,) * 6] + [(strings.index(name), kind, flags, address, offset, len(blob)) for name, kind, flags, address, offset, blob in
                         zip((b'.data', b'.text', b'.shstrtab'), (1, 1, 3), (3, 6, 0), (base, code_at, 0), offsets, blobs)]
    head = b'\x7fELF\x02\x01\x01' + bytes(9) + struct.pack('<HHIQQQIHHHHHH', 3, 183, 1, 0, 0, offsets[2] + len(strings), 0, 64, 0, 0, 64, 4, 3)
    return head + b''.join(blobs) + b''.join(struct.pack('<IIQQQQIIQQ', *row, 0, 0, 1, 0) for row in rows)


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

    def test_an_unknown_android_is_taken_for_the_newest_one_and_unmounted(self):
        self.put('vendor_a/firmware/gpu.fw', b'odd')
        old, new = self.known(b'old'), self.known(b'new')
        old['id'], new['id'] = 'os3', 'os4'
        with mock.patch.object(stock_firmware, 'sets', lambda: [new, old]), stock_firmware.stock(self.shell) as reader:
            self.assertEqual(stock_firmware.installed_set(reader)['id'], 'os4')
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

    def test_os3_pinned_kc_on_os4_tablet_stages_os4_vpu_and_repins_kc(self):
        try:
            import assembly
        except ImportError as error:
            self.skipTest(str(error))
        vpu_os3 = b'vpu35-os3-binary-payload'
        vpu_os4 = b'vpu35-os4-newer-binary-payload-4096'
        amp_shared = b'amp-shared'
        os3_set = dict(id='os3.0.303', short_name='os3', files=[
            row('vpu35_4v.mbn', 'vendor_a:/vendor/firmware/vpu35_4v.mbn', vpu_os3, pin='video-vpu'),
            row('amp.fsm', 'odm_a:/odm/firmware/amp.fsm', amp_shared, pin='audio-preset'),
        ])
        os4_set = dict(id='os4.0.5', short_name='os4', files=[
            row('vpu35_4v.mbn', 'vendor_a:/vendor/firmware/vpu35_4v.mbn', vpu_os4, pin='video-vpu'),
            row('amp.fsm', 'odm_a:/odm/firmware/amp.fsm', amp_shared, pin='audio-preset'),
        ])
        # Tablet has HyperOS os4.0.5 firmware on vendor_a/odm_a, while prebuilt kext in KC was compiled against os3.0.303's pin.
        self.put('vendor_a/firmware/vpu35_4v.mbn', vpu_os4)
        self.put('odm_a/firmware/amp.fsm', amp_shared)
        fw = assembly.run_time_firmware
        kc, tree = self.root / 'kc-os3-pinned.bin', self.root / 'tree-os4'
        kc.write_bytes(
            b'HEAD'
            + fw.PIN.pack(fw.MAGIC, b'PianoVideo/vpu35_4v.mbn\0'.ljust(fw.PATH_BYTES, b'\0'),
                          len(vpu_os3), 0, hashlib.sha256(vpu_os3).digest())
            + b'MID'
            + fw.PIN.pack(fw.MAGIC, b'PianoAudio/amp.fsm\0'.ljust(fw.PATH_BYTES, b'\0'),
                          len(amp_shared), 0, hashlib.sha256(amp_shared).digest())
            + b' readable-private '
            + fw.PIN.pack(fw.MAGIC, b'PianoPower/mine.bin\0'.ljust(fw.PATH_BYTES, b'\0'),
                          4, 1, hashlib.sha256(b'mine').digest())
            + b'TAIL'
        )
        orig_len = kc.stat().st_size
        with mock.patch.object(stock_firmware, 'sets', lambda: [os3_set, os4_set]), \
                stock_firmware.stock(self.shell) as reader:
            known = stock_firmware.installed_set(reader)
            self.assertEqual(known['id'], 'os4.0.5')
            assembly.driver_files(kc, reader, known, tree)
        self.assertEqual(kc.stat().st_size, orig_len)
        self.assertEqual((tree / fw.ESP_DIR / 'PianoVideo/vpu35_4v.mbn').read_bytes(), vpu_os4)
        self.assertEqual((tree / fw.ESP_DIR / 'PianoAudio/amp.fsm').read_bytes(), amp_shared)
        pins = {p['path']: p for p in fw.kc_pins(kc)}
        self.assertEqual((pins['PianoVideo/vpu35_4v.mbn']['size'], pins['PianoVideo/vpu35_4v.mbn']['sha256']),
                         (len(vpu_os4), hashlib.sha256(vpu_os4).hexdigest()))
        # Non-private staged check passes with 0 problems, and private pin was untouched.
        public_pins = [p for p in pins.values() if not p['private']]
        found, problems = fw.staged(public_pins, tree / fw.ESP_DIR)
        self.assertEqual((len(found), problems), (2, []))
        self.assertTrue(pins['PianoPower/mine.bin']['private'])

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

        # A configuration in another form, or none: electrodes at even distances, in the form piano-thp-live reads.
        import json as _json
        for breaks in (lambda: None, lambda: [p.unlink() for p in self.root.rglob('piano_nova_*.ini')]):
            breaks()
            touch.calibrate(self.shell, touch.controller(self.shell))
            even = _json.loads((self.root / touch.CALIBRATION.lstrip('/')).read_text())
            rows, columns = even['calibration']['row_map'], even['calibration']['column_map']
            self.assertEqual((len(rows), len(columns), rows, columns), (40, 60, sorted(set(rows)), sorted(set(columns))))
            self.assertTrue(rows[-1] < 2136 and columns[-1] < 3200 and even['invert_y'])

        # Both CSOT and BOE panels get "invert_y": true in /run/piano/thp-calibration.json so BOE Y-axis is upright too.
        xmap = ', '.join(str(r * 50) for r in range(40) for _ in range(60))
        ymap = ', '.join(str(c * 50) for _ in range(40) for c in range(60))
        for panel, vendor_id in (('boe', 26), ('csot', 4)):
            ini = (
                f'project_vendor_id = {vendor_id}\n'
                'hal_row_num = 40\nhal_col_num = 60\nnormal_super_resolution = 10\n'
                'display_x_resolution = 2136\ndisplay_y_resolution = 3200\n'
                'cfg_lcd_base_edge = 10\n'
                'cfg_lcd_x_l_edge = 5\ncfg_lcd_x_r_edge = 5\ncfg_lcd_y_u_edge = 5\ncfg_lcd_y_d_edge = 5\n'
                'cfg_k_x_l_edge = 1\ncfg_k_x_r_edge = 1\ncfg_k_y_u_edge = 1\ncfg_k_y_d_edge = 1\n'
                f'default_mapping_x = {{ {xmap} }}\n'
                f'default_mapping_y = {{ {ymap} }}\n'
            )
            self.put(f'odm_a/etc/thp/piano_nova_{panel}_thp_config.ini', ini.encode())
            (node / 'device/panel_vendor').write_text(panel + '\n')
            (self.root / 'run/piano').mkdir(parents=True, exist_ok=True)
            touch.calibrate(self.shell, touch.controller(self.shell))
            cal_file = self.root / touch.CALIBRATION.lstrip('/')
            doc = _json.loads(cal_file.read_text())
            self.assertEqual((doc['project_vendor_id'], doc['invert_y']), (vendor_id, True))
            self.assertEqual(cal_file.stat().st_mode & 0o777, 0o600)

    def test_mipps_keys_come_from_this_tablets_own_batterysecret(self):
        """The charge pump's seeds and keys, each with its own, from the tablet's own vendor batterysecret, in the driver's PMIPKEY1 form;
        nothing where it is absent, cannot be read or is laid out otherwise. Made-up keys."""
        import mipps_keys
        target = self.root / 'work/mipps-keys.bin'
        self.assertIsNone(mipps_keys.build(self.shell, target))   # no batterysecret
        for count, more in ((10, {}), (10, {'adrp': True}), (1, {}), (mipps_keys.MAX_ENTRIES, {}), (10, {'others': 0}),
                            (10, {'table': ((254, 500), (2, 500), (3, 1000), (4, 1500), (5, 2500))})):   # HyperOS OS4 opens at command 254
            with self.subTest(count=count, **more):
                entries = made_up_entries(count)
                self.put('vendor_a/bin/batterysecret', batterysecret_elf(entries, **more))
                self.assertEqual(mipps_keys.build(self.shell, target), target)
                data = target.read_bytes()
                self.assertEqual((data[:8], *struct.unpack_from('<II', data, 8)), (b'PMIPKEY1', count, 48))
                self.assertEqual(data[16:-32], b''.join(seed + key for seed, key in entries))   # the other secrets are none of them
                self.assertEqual(hashlib.sha256(data[:-32]).digest(), data[-32:])   # as piano_mipps_keys_parse
                self.assertEqual(target.stat().st_mode & 0o777, 0o600)
        ten = made_up_entries(10)
        for bad in (batterysecret_elf(ten, gear=False), batterysecret_elf(ten, seeds_taken=False), batterysecret_elf(ten, keys_taken=False),
                    batterysecret_elf(ten, pairs=True), batterysecret_elf([(bytes(16), bytes(32))] * 10), batterysecret_elf(ten[:1] * 10),
                    batterysecret_elf([]), batterysecret_elf(made_up_entries(mipps_keys.MAX_ENTRIES + 1)), b'', b'not an elf',
                    batterysecret_elf(ten)[:80], batterysecret_elf(ten)[:-64]):
            target.unlink(missing_ok=True)
            self.put('vendor_a/bin/batterysecret', bad)
            self.assertIsNone(mipps_keys.build(self.shell, target))   # charging as today
            self.assertFalse(target.exists())
        target.unlink(missing_ok=True)
        self.put('vendor_a/bin/batterysecret', batterysecret_elf(ten))
        for error in (ValueError('vendor_a is not on this tablet'), RuntimeError('mount failed'), OSError(5, 'Input/output error')):
            with mock.patch.object(stock_firmware.Stock, 'root', side_effect=error):   # a partition that cannot be read stops nothing
                self.assertIsNone(mipps_keys.build(self.shell, target))
            self.assertFalse(target.exists())

    def test_the_panels_numbers_for_macos_come_from_this_tablets_android(self):
        """The fingers' and the pen's, checked and in the driver's form; nothing where Android has no such file or another form."""
        import panel_numbers
        folder = self.root / 'work/numbers'
        target, pro = folder / 'piano-touch.numbers', folder / 'piano-touch-pro.numbers'
        both = {panel_numbers.PATH: target, panel_numbers.PRO_PATH: pro}
        self.assertEqual(panel_numbers.build(self.shell, folder), {})   # no controller
        node = self.root / 'sys/class/misc/nvt-thp-0'
        (node / 'device').mkdir(parents=True)
        for panel, vendor in (('boe', 26), ('csot', 4)):
            (node / 'device/panel_vendor').write_text(panel + '\n')
            place = f'odm_a/etc/thp/piano_nova_{panel}_thp_config.ini'
            self.assertEqual(panel_numbers.build(self.shell, folder), {})   # no file
            self.put(place, thp_configuration(vendor))
            self.assertEqual(panel_numbers.build(self.shell, folder), both)
            data = target.read_bytes()
            self.assertEqual((data[:8], len(data), struct.unpack_from('<4I', data, 8)), (b'PianoTN1', 988, (1, 988, vendor, 1)))
            self.assertEqual(struct.unpack_from('<40i', data, 24), tuple(27 + 53 * i for i in range(40)))
            self.assertEqual(struct.unpack_from('<i', data, 24 + 4 * 105)[0], 100)   # the pen's first
            # This pen's own profile is taken, not the other vendor's in the same file.
            rate = struct.unpack_from('<i', data, 24 + 4 * (105 + 1 + 40 + 60 + 6 + 6 + 2))[0]
            self.assertEqual(rate, 11)
            # The Focus Pen Pro's in a file of their own: the same fingers, its profile.
            other = pro.read_bytes()
            self.assertEqual((len(other), struct.unpack_from('<4I', other, 8)), (988, (1, 988, vendor, 2)))
            self.assertEqual(other[24:24 + 4 * 105], data[24:24 + 4 * 105])
            self.assertNotEqual(struct.unpack_from('<i', other, 24 + 4 * (105 + 1 + 40 + 60 + 6 + 6 + 2))[0], rate)
            for text, size in ((thp_configuration(vendor).replace(b'stylus_en=1', b'stylus_en=0'), 448),   # no pen: the fingers all the same
                               (thp_configuration(30 - vendor), None), (b'something else', None),
                               (thp_configuration(vendor).replace(b'hal_row_num=40', b'hal_row_num=41'), None)):
                target.unlink(missing_ok=True)
                pro.unlink(missing_ok=True)
                self.put(place, text)
                with mock.patch('builtins.print') as said:
                    built = panel_numbers.build(self.shell, folder)
                self.assertEqual({path: file.stat().st_size for path, file in built.items()}, {panel_numbers.PATH: size} if size else {})
                self.assertEqual((target.exists(), pro.exists()), (size is not None, False))
                self.assertIn('touch-numbers', said.call_args.args[0])
        with mock.patch.object(panel_numbers.generator, 'load', side_effect=AttributeError('not foreseen')):
            self.put(place, thp_configuration(vendor))
            self.assertEqual(panel_numbers.build(self.shell, folder), {})   # an installation never stops here

    def test_the_speakers_tuning_and_calibration_come_from_this_tablets_hyperos(self):
        """The stock protection's parameters and the coils' resistance in the driver's one file; nothing, and no stop, where HyperOS has no such
        data or data of another form. Nothing of the data is said, and neither partition is written."""
        import speaker_tuning as speakers
        tool, target = speakers._tool('spk-prot-extract'), self.root / 'work/spk-own.bin'
        acdb, coils = tool.synthetic_acdb()[0], struct.pack('<4I', 27001, 27502, 28003, 28504)
        params = tool.pack(tool.collect(tool.Acdb(acdb)))
        calibration, resistance = 'odm_a/' + speakers.ACDB, 'persist/' + speakers.COILS

        def build(serial='0A1B2C3D'):
            target.unlink(missing_ok=True)
            with mock.patch('builtins.print') as said:
                built = speakers.build(self.shell, target, serial)
            self.assertEqual((built, target.exists()), (target, True) if built else (None, False))
            self.assertEqual(said.call_count, 1)
            line = said.call_args.args[0]
            self.assertTrue(line.startswith('CHECK note speaker-tuning taken='), line)
            return built and target.read_bytes(), line.removeprefix('CHECK note speaker-tuning ')

        self.assertEqual(build(), (None, 'taken=none step=tuning error=FileNotFoundError'))
        self.put(calibration, acdb)
        self.assertEqual(build(), (None, 'taken=none step=calibration error=FileNotFoundError'))
        self.put(resistance, coils)
        before = {path: path.read_bytes() for path in (self.root / 'files').rglob('*') if path.is_file()}
        self.shell.commands.clear()
        data, line = build()
        self.assertEqual(line, 'taken=protection no_dolby=table')
        self.assertEqual(data[:8] + data[8:24], b'PSPKOWN1' + struct.pack('<4I', len(params), 16, 0, 0))
        self.assertEqual(data[24:40], hashlib.sha256(b'piano-speaker-1:0a1b2c3d').digest()[:16])
        self.assertEqual(data[40:-32], params + coils)
        self.assertEqual(data[-32:], hashlib.sha256(data[:-32]).digest())
        self.assertEqual(target.stat().st_mode & 0o777, 0o600)
        mounts = [c for c in self.shell.commands if 'mount -t' in c]
        self.assertEqual(len(mounts), 2)
        self.assertTrue(all('-o ro' in part for c in mounts for part in c.split(';')[1].split('||')), mounts)
        self.assertTrue(all('noload' in part for c in mounts for part in c.split('||') if 'ext4' in part), mounts)
        persist = [c for c in self.shell.commands if 'persist' in c]
        self.assertEqual(persist[0], 'blockdev --setro /dev/disk/by-partlabel/persist')   # before it is mounted
        self.assertEqual(before, {path: path.read_bytes() for path in (self.root / 'files').rglob('*') if path.is_file()})
        self.assertEqual(list((self.root / 'run/stock').glob('persist')), [])   # unmounted

        # Whose file it is shows in the mark alone; a tablet without a serial number gets none.
        other = build('0a1b2c3e')[0]
        self.assertNotEqual(other[24:40], data[24:40])
        self.assertEqual(other[40:-32], data[40:-32])
        self.assertEqual(build(''), (None, 'taken=none step=tablet error=ValueError'))

        # Calibration that is missing in part, empty, or of no voice coil.
        for bad in (b'', coils[:12], coils + b'\0', bytes(16), b'\xff' * 16, struct.pack('<4I', 27001, 8191, 28003, 28504),
                    struct.pack('<4I', 27001, 27502, 65537, 28504)):
            self.put(resistance, bad)
            self.assertIn(build(), [(None, f'taken=none step=calibration error={name}') for name in ('ValueError', 'AcdbError')])
        self.put(resistance, coils)
        # The tuning of another tablet's speakers, another form of the file, a damaged one.
        for bad in (tool.synthetic_acdb(lane_vi=2)[0], tool.synthetic_acdb(modules_override=[(0x07001015, 0x4032)])[0],
                    tool.synthetic_acdb(keyed_only=True)[0], b'', b'something else', acdb[:len(acdb) // 2], acdb[:-4], bytes(len(acdb))):
            self.put(calibration, bad)
            built, line = build()
            self.assertIsNone(built)
            self.assertRegex(line, r'^taken=none step=tuning error=\w+$')
        self.put(calibration, acdb)

        # With the table of the Dolby parameters, which no release has: in the same file, and never in the protection's way.
        table, sound = self.root / 'table', mock.Mock()
        table.write_text('made up')
        sound.build.return_value = (['entry'], 7, {}, 0, [])
        sound.pack.return_value = b'PMIPmade up.'
        real = speakers._tool
        with mock.patch.object(speakers, 'DOLBY_MAP', table), \
                mock.patch.object(speakers, '_tool', lambda name: sound if 'dolby' in name else real(name)):
            self.assertEqual(build(), (data, 'taken=protection no_dolby=FileNotFoundError'))
            self.put('odm_a/' + speakers.DOLBY, b'<xml/>')
            whole, line = build()
            self.assertEqual((whole[8:24], whole[40:-32]), (struct.pack('<4I', len(params), 16, 12, 0), params + coils + b'PMIPmade up.'))
            self.assertEqual(line, 'taken=protection+dolby')
            self.assertEqual(sound.build.call_args.args, (acdb, b'<xml/>', 'made up', 'Movie'))
            sound.build.side_effect = KeyError('a value of the data')
            self.assertEqual(build(), (data, 'taken=protection no_dolby=KeyError'))
        with mock.patch.object(speakers, '_tool', side_effect=AttributeError('not foreseen')):
            self.assertEqual(build(), (None, 'taken=none step=tuning error=AttributeError'))   # an installation never stops here

    def test_the_fingerprint_sensors_files_come_from_this_tablets_hyperos(self):
        """The application in one file and the two models out of the library, with their digests; nothing, and no stop, where one is missing or of
        another form. Both partitions are only read, and no digest is said."""
        import fingerprint
        target = self.root / 'work/fingerprint'
        segment = b'made-up code of the application'
        head = b'\x7fELF\x02' + bytes(27) + struct.pack('<Q', 64) + bytes(14) + struct.pack('<HH', 56, 2) + bytes(6)
        mdt = head + struct.pack('<II6Q', 0, 0, 0, 0, 0, 176, 0, 0) + struct.pack('<II6Q', 1, 5, 4096, 0, 0, len(segment), len(segment), 0)
        models = {name: hashlib.sha256(name.encode()).digest() * (size // 32) for name, size in fingerprint.MODELS.values()}
        models = {name: data + bytes(size - len(data)) for (name, data), (_, size) in zip(models.items(), fingerprint.MODELS.values())}

        def library(names=tuple(models), short=0):
            """One loaded segment: program headers, dynamic table, symbols, strings, data; addresses are file offsets."""
            strings = b'\0' + b''.join(name.encode() + b'\0' for name in names)
            dynamic, symbols = 64 + 2 * 56, 64 + 2 * 56 + 4 * 16
            text = symbols + 24 * (len(names) + 1)
            at, rows, label = text + len(strings), bytes(24), 1
            for name in names:
                rows += struct.pack('<IBBHQQ', label, 17, 0, 5, at, len(models[name]) - short)
                label, at = label + len(name) + 1, at + len(models[name])
            table = struct.pack('<8Q', 5, text, 6, symbols, 10, len(strings), 0, 0)
            whole = table + rows + strings + b''.join(models[name] for name in names)
            total = dynamic + len(whole)
            return (b'\x7fELF\x02' + bytes(27) + struct.pack('<Q', 64) + bytes(14) + struct.pack('<HH', 56, 2) + bytes(6)
                    + struct.pack('<II6Q', 1, 4, 0, 0, 0, total, total, 0) + struct.pack('<II6Q', 2, 4, dynamic, dynamic, 0, 64, 64, 0) + whole)

        def build():
            with mock.patch('builtins.print') as said:
                files = fingerprint.build(self.shell, target)
            self.assertEqual(said.call_count, 1)
            return files, said.call_args.args[0].removeprefix('CHECK note fingerprint ')

        self.assertEqual(build(), ({}, 'taken=none step=application error=FileNotFoundError'))
        self.put('modem_a/image/gfpia.mdt', mdt)
        self.assertEqual(build(), ({}, 'taken=none step=application error=FileNotFoundError'))   # its code is in a file of its own
        self.put('modem_a/image/gfpia.b01', segment)
        self.assertEqual(build(), ({}, 'taken=none step=models error=FileNotFoundError'))
        for bad in (b'', b'not a library', library()[:3000], library(names=tuple(models)[:1]), library(short=1)):
            self.put('odm_a/lib64/libgf_hal.so', bad)
            files, line = build()
            self.assertEqual(files, {})
            self.assertRegex(line, r'^taken=none step=models error=\w+$')
        self.assertFalse(target.exists())
        self.put('odm_a/lib64/libgf_hal.so', library())
        before = {path: path.read_bytes() for path in (self.root / 'files').rglob('*') if path.is_file()}
        self.shell.commands.clear()
        files, line = build()
        self.assertEqual(line, 'taken=all')
        self.assertEqual(list(files), [fingerprint.APPLICATION, *fingerprint.MODELS, fingerprint.SUMS])
        self.assertEqual(files[fingerprint.APPLICATION].read_bytes(), mdt + bytes(4096 - len(mdt)) + segment)
        for name, (label, _) in fingerprint.MODELS.items():
            self.assertEqual(files[name].read_bytes(), models[label])
        listed = dict(reversed(line.split('  ')) for line in files[fingerprint.SUMS].read_text().splitlines())
        self.assertEqual(listed, {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in files.items() if name != fingerprint.SUMS})
        mounts = [c for c in self.shell.commands if 'mount -t' in c]
        self.assertEqual(len(mounts), 2)
        self.assertTrue(all('-o ro' in part for c in mounts for part in c.split(';')[1].split('||')), mounts)
        self.assertEqual(before, {path: path.read_bytes() for path in (self.root / 'files').rglob('*') if path.is_file()})
        # What macOS's boot task asks for, by the same names in the same place.
        script = (stock_firmware.REPO / 'tooling/native/piano-touchid/piano-touchid.sh').read_text()
        self.assertIn(f'on_esp={fingerprint.FOLDER}\n', script)
        self.assertIn('for name in ' + ' '.join([fingerprint.APPLICATION, *fingerprint.MODELS]) + '; do', script)

    def test_the_speakers_tuning_of_an_android_in_slot_b(self):
        import speaker_tuning as speakers
        (self.root / stock_firmware.SUPER.lstrip('/')).write_bytes(super_image({'odm_a': [], 'odm_b': [(8, 2048)]}))
        self.put('odm_b/' + speakers.ACDB, speakers._tool('spk-prot-extract').synthetic_acdb()[0])
        self.put('persist/' + speakers.COILS, struct.pack('<4I', 27001, 27502, 28003, 28504))
        target = self.root / 'work/spk-own.bin'
        self.assertEqual(speakers.build(self.shell, target, '0a1b2c3d'), target)

    def test_slot_b_super_and_modem_extract_touch_wifi_keyboard_sensors_and_kext_firmware(self):
        """Even after fastboot --set-active=a on a Slot-B OTA tablet (where odm_a/vendor_a have 0 extents and odm_b/vendor_b/modem_b
        hold the system), touch, stage-firmware, sensors and stock_firmware extract everything from Slot B."""
        (self.root / stock_firmware.SUPER.lstrip('/')).write_bytes(
            super_image({'odm_a': [], 'odm_b': [(8, 2048)], 'vendor_a': [], 'vendor_b': [(16, 4096)]}))
        self.put('vendor_b/firmware/gpu.fw', b'new')
        self.put('vendor_b/firmware/zap.mbn', b'ZAP')
        self.put('odm_b/firmware/amp.fsm', b'amp')
        self.put('dsp_b/image/dsp.mbn', b'dsp')
        self.put('vendor_b/etc/sensors/config/a.json', b'vendor')
        self.put('odm_b/etc/sensors/config/b.json', b'odm')
        self.put('odm_b/etc/thp/piano_nova_boe_thp_config.ini', b'boe')

        loader = importlib.machinery.SourceFileLoader('stage_firmware_b', str(Path(__file__).resolve().parents[1] / 'stage-firmware'))
        tool = importlib.util.module_from_spec(importlib.util.spec_from_loader('stage_firmware_b', loader))
        loader.exec_module(tool)
        for partition, folder, _, names in tool.FILES:
            place = {'modem_a': 'modem_b/', 'odm_a': 'odm_b/'}[partition] + folder
            for name in ('adsp.mdt', 'adsp.b01', 'adsp_dtb.mbn') if isinstance(names, str) else names:
                if name not in tool.OPTIONAL:
                    self.put(f'{place}/{name}', name.encode())
        mdt = bytearray(64 + 56 * 2)
        mdt[:6] = b'\x7fELF\x02\x01'
        struct.pack_into('<Q', mdt, 32, 64)
        struct.pack_into('<HH', mdt, 54, 56, 2)
        struct.pack_into('<II6Q', mdt, 64, 0, 0, 0, 0, 0, 0x100, 0x100, 0x1000)
        struct.pack_into('<II6Q', mdt, 64 + 56, 1, 0, 0x1000, 0, 0, 4, 4, 0x1000)
        self.put('modem_b/image/devauth.mdt', bytes(mdt))
        self.put('modem_b/image/devauth.b00', bytes(mdt))
        self.put('modem_b/image/devauth.b01', b'auth')

        node = self.root / 'sys/class/misc/nvt-thp-0'
        (node / 'device').mkdir(parents=True)
        (node / 'device/panel_vendor').write_text('boe\n')
        with mock.patch.object(touch.subprocess, 'run') as run:
            touch.calibrate(self.shell, touch.controller(self.shell))
        self.assertIn('/run/stock/odm_b/', str(run.call_args.args[0][run.call_args.args[0].index('--input') + 1]))

        with stock_firmware.stock(self.shell) as reader:
            self.assertEqual(tool.stage(self.shell, reader), [])
        self.assertTrue((self.shell.path(tool.PLACE) / tool.WIFI / 'amss.bin').is_file())
        self.assertTrue((self.shell.path(tool.PLACE) / 'novatek/piano/novatek_nt36532_piano_fw_boe.bin').is_file())
        self.assertTrue((self.shell.path(tool.PLACE) / 'nanosic/piano/MCU_Upgrade.bin').is_file())
        self.assertEqual(self.shell.path(tool.DEVAUTH_TARGET).read_bytes()[0x1000:0x1004], b'auth')

        with mock.patch.object(stock_firmware, 'sets', lambda: [self.known(b'old'), self.known(b'new')]):
            with stock_firmware.stock(self.shell) as reader:
                known = stock_firmware.installed_set(reader)
                self.assertEqual(known['id'], 'new')
                found = stock_firmware.collect(reader, known, ['gpu.fw', 'zap.mbn', 'dsp.mbn', 'amp.fsm'])
                self.assertEqual(found['gpu.fw'], b'new')
                self.assertEqual(found['dsp.mbn'], b'dsp')
        self.assertTrue(any('stock-odm_b' in c for c in self.shell.commands))
        self.assertTrue(any('stock-vendor_b' in c for c in self.shell.commands))
        self.assertEqual(list((self.root / 'run/stock').glob('*_b')), [])

    def test_cross_set_minor_ota_firmware_matching_and_majority_short_name(self):
        """A minor HyperOS OTA whose files span os3 and os4 (or whose telling files changed while shared files still match)
        accepts every file matching any known set, chooses short_name by whichever set matched more files, and fails only
        when a required driver firmware binary matches no known set."""
        os3 = dict(id='os3.0.303', short_name='os3', files=[
            row('sqe.fw', 'vendor_a:/vendor/firmware/sqe.fw', b'sqe3', pin='gpu-sqe'),
            row('aqe.fw', 'vendor_a:/vendor/firmware/aqe.fw', b'aqe3', pin='gpu-aqe'),
            row('vpu.mbn', 'vendor_a:/vendor/firmware/vpu.mbn', b'vpu3', pin='video-vpu'),
            row('amp.fsm', 'odm_a:/odm/firmware/amp.fsm', b'amp-shared', pin='audio-preset'),
            row('zap.mbn', 'odm_a:/odm/firmware/zap.mbn', b'zap0', pin='gpu-zap', informational=True),
        ])
        os4 = dict(id='os4.0.5', short_name='os4', files=[
            row('sqe.fw', 'vendor_a:/vendor/firmware/sqe.fw', b'sqe4', pin='gpu-sqe'),
            row('aqe.fw', 'vendor_a:/vendor/firmware/aqe.fw', b'aqe4', pin='gpu-aqe'),
            row('vpu.mbn', 'vendor_a:/vendor/firmware/vpu.mbn', b'vpu4', pin='video-vpu'),
            row('amp.fsm', 'odm_a:/odm/firmware/amp.fsm', b'amp-shared', pin='audio-preset'),
            row('zap.mbn', 'odm_a:/odm/firmware/zap.mbn', b'zap1', pin='gpu-zap', informational=True),
        ])
        # Minor OTA: first telling key ('gpu-aqe') still has os3's binary, while sqe.fw + vpu.mbn have os4's (2 os4 vs 1 os3).
        self.put('vendor_a/firmware/aqe.fw', b'aqe3')
        self.put('vendor_a/firmware/sqe.fw', b'sqe4')
        self.put('vendor_a/firmware/vpu.mbn', b'vpu4')
        self.put('odm_a/firmware/amp.fsm', b'amp-shared')
        self.put('odm_a/firmware/zap.mbn', b'UNIT')   # unit-signed 4-byte zap
        with mock.patch.object(stock_firmware, 'sets', lambda: [os3, os4]):
            with stock_firmware.stock(self.shell) as reader:
                known = stock_firmware.installed_set(reader)
                self.assertEqual(known['short_name'], 'os4')
                # Even if a caller started with os3, collect() accepts cross-set files and updates short_name to os4 (majority).
                started_os3 = dict(os3)
                found = stock_firmware.collect(reader, started_os3, ['aqe.fw', 'sqe.fw', 'vpu.mbn', 'amp.fsm', 'zap.mbn'])
                self.assertEqual(found, {'aqe.fw': b'aqe3', 'sqe.fw': b'sqe4', 'vpu.mbn': b'vpu4',
                                         'amp.fsm': b'amp-shared', 'zap.mbn': b'UNIT'})
                self.assertEqual((started_os3['id'], started_os3['short_name']), ('os4.0.5', 'os4'))

                # If telling files changed in a minor OTA, installed_set() still succeeds via shared vendor/odm files,
                # and collect() accepts matching files and fails ONLY when a requested file matches NO known set.
                self.put('vendor_a/firmware/aqe.fw', b'aqe-ota')
                self.put('vendor_a/firmware/sqe.fw', b'sqe-ota')
                self.put('vendor_a/firmware/vpu.mbn', b'vpu4')
                known2 = stock_firmware.installed_set(reader)
                self.assertIn(known2['short_name'], ('os3', 'os4'))
                ok = stock_firmware.collect(reader, known2, ['vpu.mbn', 'amp.fsm', 'zap.mbn'])
                self.assertEqual(ok['vpu.mbn'], b'vpu4')
                self.assertEqual(known2['short_name'], 'os4')
                with self.assertRaisesRegex(ValueError, 'do not hold aqe.fw'):
                    stock_firmware.collect(reader, known2, ['vpu.mbn', 'aqe.fw'])

    def test_minor_ota_stock_firmware_fallback_and_structural_guards(self):
        """A minor HyperOS 4/5 OTA that updates vpu35_4v.mbn, gen80000_sqe.fw and fs19xx.fsm beyond committed known-set
        SHA-256 tables is accepted from the tablet's own read-only Android partitions and repinned in KC once structural
        ELF/bounds checks pass, while corrupt non-ELF or truncated blobs are still rejected."""
        try:
            import assembly
        except ImportError as error:
            self.skipTest(str(error))

        vpu_os4 = b'\x7fELF\x02\x01' + (b'os4-vpu-' * 32)
        vpu_ota = b'\x7fELF\x02\x01' + (b'os406-minor-ota-vpu-' * 32)
        sqe_os4 = b'os4-sqe-microcode-' * 8
        sqe_ota = b'os406-minor-ota-sqe-microcode-' * 8
        fsm_os4 = b'FSM-OS4-' * 16
        fsm_ota = b'FSM-OS406-OTA-' * 16
        zap_ota = b'\x7fELF\x02\x01' + (b'unit-zap-' * 16)
        bt_ota = b'MBN-BT-RAMPATCH-' * 16  # non-ELF .mbn (BT rampatch)

        os3 = dict(id='os3.0.303', short_name='os3', files=[
            row('vpu35_4v.mbn', 'odm_a:/odm/firmware/vpu35_4v.mbn', b'\x7fELF' + b'3' * 120, pin='video'),
            row('gen80000_sqe.fw', 'vendor_a:/vendor/firmware/gen80000_sqe.fw', b'3' * 120, pin='gpu-sqe'),
            row('fs19xx.fsm', 'odm_a:/odm/firmware/fs19xx.fsm', fsm_os4, pin='audio-preset'),
            row('gen80000_zap.mbn', 'odm_a:/odm/firmware/gen80000_zap.mbn', b'\x7fELF' + b'z' * 120, pin='gpu-zap', informational=True),
            row('gngbtfw20.mbn', 'bluetooth_a:image/gngbtfw20.mbn', b'B' * 120, pin='bt-rampatch', informational=True),
        ])
        os4 = dict(id='os4.0.5', short_name='os4', files=[
            row('vpu35_4v.mbn', 'odm_a:/odm/firmware/vpu35_4v.mbn', vpu_os4, pin='video'),
            row('gen80000_sqe.fw', 'vendor_a:/vendor/firmware/gen80000_sqe.fw', sqe_os4, pin='gpu-sqe'),
            row('fs19xx.fsm', 'odm_a:/odm/firmware/fs19xx.fsm', fsm_os4, pin='audio-preset'),
            row('gen80000_zap.mbn', 'odm_a:/odm/firmware/gen80000_zap.mbn', b'\x7fELF' + b'Z' * 128, pin='gpu-zap', informational=True),
            row('brhbtfw20.mbn', 'bluetooth_a:image/brhbtfw20.mbn', b'R' * 128, pin='bt-rampatch-20', informational=True),
        ])

        # Every single vendor/odm/bluetooth file on the tablet has a brand-new minor-OTA digest and size!
        self.put('odm_a/firmware/vpu35_4v.mbn', vpu_ota)
        self.put('vendor_a/firmware/gen80000_sqe.fw', sqe_ota)
        self.put('odm_a/firmware/fs19xx.fsm', fsm_ota)
        self.put('odm_a/firmware/gen80000_zap.mbn', zap_ota)
        self.put('bluetooth_a/image/brhbtfw20.mbn', bt_ota)

        fw = assembly.run_time_firmware
        kc, tree = self.root / 'kc-ota.bin', self.root / 'tree-ota'
        kc.write_bytes(
            b'HEAD'
            + fw.PIN.pack(fw.MAGIC, b'PianoVideo/vpu35_4v.mbn\0'.ljust(fw.PATH_BYTES, b'\0'),
                          len(vpu_os4), 0, hashlib.sha256(vpu_os4).digest())
            + b'MID'
            + fw.PIN.pack(fw.MAGIC, b'PianoAudio/fs19xx.fsm\0'.ljust(fw.PATH_BYTES, b'\0'),
                          len(fsm_os4), 0, hashlib.sha256(fsm_os4).digest())
            + b'TAIL'
        )
        with mock.patch.object(stock_firmware, 'sets', lambda: [os3, os4]), \
                stock_firmware.stock(self.shell) as reader:
            known = stock_firmware.installed_set(reader)
            self.assertEqual(known['id'], 'os4.0.5')
            embedded = stock_firmware.collect(reader, known, ['qcom/gen80000_sqe.fw', 'gen80000_zap.mbn', 'brhbtfw20.mbn'])
            self.assertEqual(embedded['qcom/gen80000_sqe.fw'], sqe_ota)
            self.assertEqual(embedded['gen80000_zap.mbn'], zap_ota)
            self.assertEqual(embedded['brhbtfw20.mbn'], bt_ota)
            assembly.driver_files(kc, reader, known, tree)

            pins = {p['path']: p for p in fw.kc_pins(kc)}
            self.assertEqual((pins['PianoVideo/vpu35_4v.mbn']['size'], pins['PianoVideo/vpu35_4v.mbn']['sha256']),
                             (len(vpu_ota), hashlib.sha256(vpu_ota).hexdigest()))
            self.assertEqual((pins['PianoAudio/fs19xx.fsm']['size'], pins['PianoAudio/fs19xx.fsm']['sha256']),
                             (len(fsm_ota), hashlib.sha256(fsm_ota).hexdigest()))

            # Corrupt non-ELF vpu35_4v.mbn or oversized fs19xx.fsm is still rejected.
            self.put('odm_a/firmware/vpu35_4v.mbn', b'NOT_AN_ELF_HEADER' * 16)
            self.assertEqual(stock_firmware.collect(reader, known, ['vpu35_4v.mbn']), {})
            self.put('odm_a/firmware/fs19xx.fsm', b'X' * ((64 << 10) + 1))
            self.assertEqual(stock_firmware.collect(reader, known, ['fs19xx.fsm']), {})


if __name__ == '__main__':
    unittest.main()
