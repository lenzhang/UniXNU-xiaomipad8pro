#!/usr/bin/env python3
"""Verify synthetic Android v2 containers with an in-memory FAT file listing, and the builders' pool-only rule (build-ram-images.py's
preflight and the verifier's FAIL row: a pool-only line needs data-persist=2)."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest.mock import patch


def load(name):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


vr = load('verify-ram-images')
builder = load('build-ram-images')
PAGE = 2048
POOL_ROOT = b'0032966A-79AD-4C43-AF81-7C3AC780C43B'     # pad1's PianoOS: the pool's lower root volume, what XNU waits for
POOL_UPPER = b'9A0E8F4C-BCFB-42F1-8DD2-8D1175536B18'    # pad1's PianoSystemOSFix: the pool's upper volume
POOL_SEED = b'DBRDISK1' + struct.pack('<II', 1, 4096) + struct.pack('<QQ', 128 << 30, 0)   # the installed pool's 32-byte seed
POOL_ROW = 'FAIL  pool-only boots only with one native-ufs-pool-only=1 and one data-persist=2'


def digest(data):
    return hashlib.sha256(data).hexdigest()


def pages(data):
    return data + bytes(-len(data) % PAGE)


def node(name, properties=(), children=()):
    props = [('name', name.encode() + b'\0'), *properties]
    return (struct.pack('<II', len(props), len(children)) +
            b''.join(key.encode().ljust(32, b'\0') + struct.pack('<I', len(data)) + data + bytes(-len(data) % 4)
                     for key, data in props) + b''.join(children))


class VerifyRamImages(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.image = self.root / 'boot.img'
        self.record = self.root / 'build.json'
        self.registry = self.root / 'warm.json'
        self.fd, self.dtb, self.payload = b'fixture FD', b'fixture DTB', b'fixture FAT'
        (self.root / 'fd').write_bytes(self.fd)
        (self.root / 'dtb').write_bytes(self.dtb)
        shim = bytearray(64)
        struct.pack_into('<QQQ', shim, 8, 0, PAGE, 0xa)
        shim[56:60] = b'ARM\x64'
        kernel = bytes(shim) + self.fd + self.dtb
        header = vr.HEADER.pack(b'ANDROID!', len(kernel), 0x8000, len(self.payload), 0x1000000, 0, 0, 0x100,
                                PAGE, 2, 0, b'', b'', vr.mkbootimg_id(kernel, self.payload, self.dtb), b'',
                                0, 0, vr.HEADER.size, len(self.dtb), 0x1f00000)
        self.data = b''.join(map(pages, (header, kernel, self.payload, self.dtb)))
        self.image.write_bytes(self.data)
        (self.root / 'reference.img').write_bytes(self.data)
        self.info = {'shim_bytes': len(shim), 'payload_sha256': digest(self.payload)}
        self.build = {'fd': {'file': 'fd', 'sha256': digest(self.fd)}, 'dtb_sha256': digest(self.dtb),
                      'images': {self.image.name: self.info}}
        self.files = {'EFI/UniXNU/unixnu.toml': b'version = 1\n[[entry]]\ntype = "action"\n'}

    def verify(self, *args, write_record=True):
        if write_record:
            self.record.write_text(json.dumps(self.build))
        files = {name: (len(data), digest(data), data.decode() if name.endswith('.toml') else None)
                 for name, data in self.files.items()}
        output = io.StringIO()
        with contextlib.redirect_stdout(output), patch.object(vr, 'WARM_SEEDS', self.registry), \
                patch.object(vr, 'fat_files', return_value=(True, files)), \
                patch.object(vr, 'fat_file', side_effect=lambda _, name: self.files[name]):
            code = vr.main([str(self.record), '--reference', str(self.root / 'reference.img'),
                            '--fd', str(self.root / 'fd'), '--dtb', str(self.root / 'dtb'), *map(str, args)])
        return code, output.getvalue()

    def check_result(self, status, item, *args, **kwargs):
        code, output = self.verify(*args, **kwargs)
        self.assertEqual(code, status, output)
        self.assertIn(item, output)

    def macos(self, args, guard=False, tail=None):
        self.files['EFI/UniXNU/unixnu.toml'] = f'[[entry]]\ntype = "xnu"\nargs = "{args}"\n'.encode()
        props = [('test-root', vr.ROOT_27_3 + b'\0')]
        if tail:
            props.append(('piano-boot-args-ram', tail.encode() + b'\0'))
        kc, adt, trust, seed = vr.PAYLOADS
        self.files.update({
            kc: b'fixture KC' + (b'\0data-store-replace\0' if guard else b''),
            adt: node('device-tree', children=[node('chosen', props, [node('memory-map')])]),
            trust: b'fixture trust',
            seed: b'fixture seed',
        })
        self.info.update({key: digest(self.files[name]) for name, key in vr.PAYLOADS.items()})

    def test_unsigned_and_explicit_path(self):
        self.check_result(0, 'PASS: 0 failure(s)')
        signed = self.root / 'boot-signed.img'
        signed.write_bytes(self.data)
        self.check_result(0, 'PASS: 0 failure(s)', signed)
        unrecorded = self.root / 'other.img'
        unrecorded.write_bytes(self.data)
        self.check_result(1, 'image record for other.img', unrecorded)

    def test_auto_boot_requires_zero_timeout_and_an_xnu_default(self):
        self.macos('')
        menu = self.files['EFI/UniXNU/unixnu.toml'].replace(b'type = "xnu"', b'id = "macos"\ntype = "xnu"')
        cases = (
            (0, 'macos', 0),
            (5, 'macos', 1),
            (-1, 'macos', 1),
            (0, 'reset', 1),
        )
        for timeout, default, result in cases:
            with self.subTest(timeout=timeout, default=default):
                settings = f'[boot]\ntimeout = {timeout}\ndefault = "{default}"\n'.encode()
                self.files['EFI/UniXNU/unixnu.toml'] = settings + menu
                self.check_result(result, 'boot menu automatically starts the default XNU entry', '--require-auto-boot')

    def test_required_default_boot_arg_uses_adt_precedence(self):
        flag = 'piano-dpu-dyn-refresh'
        for loader, tail, expected in (
            (f'{flag}=0', f'{flag}=1 vendor-optional=enabled', 0),
            (f'{flag}=1', f'{flag}=1', 0),
            (f'{flag}=1', f'{flag}=0', 1),
            ('', 'vendor-optional=enabled', 1),
        ):
            with self.subTest(loader=loader, tail=tail):
                self.macos(f'piano-boot-args=ram {loader}', tail=tail)
                key = 'EFI/UniXNU/unixnu.toml'
                self.files[key] = (b'[boot]\ntimeout = 0\ndefault = "macos"\n'
                                   + self.files[key].replace(b'type = "xnu"', b'id = "macos"\ntype = "xnu"'))
                self.check_result(expected, f'default XNU entry sets {flag}=1 after the ADT merge',
                                  '--require-boot-arg', f'{flag}=1')


    def test_bad_record(self):
        self.record.write_text('{')
        self.check_result(1, 'FAIL: 1 failure(s)', write_record=False)
        with patch.dict(self.build, {'images': {}}):
            self.check_result(1, 'build record has no images')
        del self.info['payload_sha256']
        self.check_result(1, 'missing or invalid payload_sha256')

    def test_container_bounds(self):
        with patch.object(vr, 'IMAGE_MAX_BYTES', len(self.data)):
            self.check_result(0, 'PASS: 0 failure(s)')
            self.image.write_bytes(self.data + b'\0')
            self.check_result(1, 'exceeds')
        self.image.write_bytes(self.data[:-1])
        self.check_result(1, 'sections extend beyond the file')
        invalid = bytearray(self.data)
        struct.pack_into('<I', invalid, 36, 0)
        self.image.write_bytes(invalid)
        self.check_result(1, 'invalid boot image page size')
        self.image.write_bytes(self.data[:vr.HEADER.size - 1])
        self.check_result(1, 'truncated Android boot image header')

    def test_recorded_image_hash_covers_padding_and_signed_prefix(self):
        self.info.update(sha256=digest(self.data), bytes=len(self.data))
        self.check_result(0, 'image bytes match the build record')
        signed = self.root / 'boot-signed.img'
        signed.write_bytes(self.data + b'fixture footer')
        self.check_result(0, 'image bytes match the build record', signed)
        modified = bytearray(self.data)
        modified[PAGE - 1] = 1  # Outside the sections hashed by mkbootimg.
        self.image.write_bytes(modified)
        signed.write_bytes(modified + b'fixture footer')
        self.check_result(1, 'image bytes match the build record')
        self.check_result(1, 'image bytes match the build record', signed)

    def test_mkbootimg_id_known_encoding(self):
        self.assertEqual(vr.mkbootimg_id(b'kernel', b'ramdisk', b'dtb').hex(),
                         '7bfbb9fb2b9e8de49aea126a957fba6c0418c856')

    def test_builder_loads_unixnu_payload_on_this_python(self):
        scripts = self.root / 'UniXNU/scripts/unixnu'
        scripts.mkdir(parents=True)
        (scripts / '__init__.py').touch()
        (scripts / 'payload.py').write_text(
            'import os\n'
            'import tomllib\n'
            'def write_volume(stage, image, label, size_mib):\n'
            '    epoch = int(os.environ["SOURCE_DATE_EPOCH"])\n'
            '    assert all(path.stat().st_mtime == epoch for path in stage.rglob("*"))\n'
            '    image.write_text(tomllib.loads(\'value = "ready"\')["value"])\n')
        source = ('import runpy, sys; from pathlib import Path; '
                  'b = runpy.run_path(sys.argv[1]); b["uefi_payload"](Path(sys.argv[2]))')
        env = dict(os.environ, UNIXNU_RESEARCH=str(self.root))
        result = subprocess.run([sys.executable, '-c', source, builder.__file__, str(self.root)],
                                env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.root / 'payload-uefi.img').read_text(), 'ready')

    def test_missing_macos_payload_hash(self):
        self.macos('data-persist=0')
        del self.info['trust_sha256']
        self.check_result(1, 'missing or invalid trust_sha256')

    def test_verifies_every_xnu_entry_with_inline_toml_comments(self):
        self.macos('data-persist=0', guard=True)
        self.info['data_store'] = {'data_persist': 0}
        menu = 'EFI/UniXNU/unixnu.toml'
        self.files[menu] += b'[[entry]]\ntype = "xnu" # additional boot option\nargs = "data-persist=2"\n'
        self.check_result(1, 'FAIL  boot data-persist=2 matches the build record')

    def test_loader_line_byte_limit_with_adt_tail(self):
        start = 'piano-boot-args=ram '
        args = start + 'x' * (1023 - len(start))
        self.macos(args, tail='data-persist=0')
        self.check_result(0, 'ADT boot arguments resolve')
        self.macos(args[:-1] + 'é', tail='data-persist=0')
        self.check_result(1, 'exceeds the 1023-byte DarwinBoot limit')

    def test_extra_ram_handoff_requires_zeroed_descriptor_table(self):
        self.macos('data-persist=0')
        adt = list(vr.PAYLOADS)[1]
        self.info['extra_ram'] = True
        self.check_result(1, 'extra-RAM placeholder is missing')
        slab = 2 << 20
        record = struct.Struct('<QQII')
        misaligned = record.pack(0x880000001, slab, 1, 1)
        overlapping = record.pack(0x880000000, 2 * slab, 1, 1) + record.pack(0x880200000, slab, 1, 1)
        for records, status in ((b'', 0), (misaligned, 1), (overlapping, 1)):
            with self.subTest(records=records):
                props = [('test-root', vr.ROOT_27_3 + b'\0'), ('piano-extra-ram', records.ljust(384, b'\0'))]
                self.files[adt] = node('device-tree', children=[node('chosen', props)])
                self.info['adt_sha256'] = digest(self.files[adt])
                self.check_result(status, '384-byte zeroed placeholder')

    def test_truncated_or_corrupt_firmware_headers(self):
        self.macos('data-persist=0')
        adt = list(vr.PAYLOADS)[1]
        chosen = node('chosen', [('test-root', vr.ROOT_27_3 + b'\0')],
                      [node('memory-map', [('GpuAddon', bytes(16))])])
        self.files[adt] = node('device-tree', children=[chosen])
        self.info['adt_sha256'] = digest(self.files[adt])
        self.info['firmware'] = {'addon': True}
        name = 'EFI/UniXNU/Payloads/kernel.macho.gpuaddon'
        fw = builder.firmware_module()
        stream = zlib.compress(b'firmware', 9)

        def addon(body):
            return struct.pack('<8sIIQ', fw.ADDON_MAGIC, 1, 0, 24 + len(body)) + body

        def entry(packed, size=8):
            return struct.pack('<IIQQ', 2, 0o644, size, len(packed)) + fw.pad8(b'f\0') + fw.pad8(packed)

        cases = (addon(b'')[:23], addon(entry(stream)[:23]), addon(entry(b'\0' + stream[1:])),
                 addon(entry(stream + b'junk')), addon(entry(stream, 2)))
        for i, blob in enumerate(cases):
            with self.subTest(case=i):
                self.files[name] = blob
                self.check_result(1, 'the addon parses')
        valid = fw.container([('f', 0o644, b'firmware')])
        self.assertEqual(valid, addon(entry(stream)))
        self.assertEqual(fw.parse_addon(valid), [('f', 0o644, b'firmware')])

    def test_malformed_gpuaddon_slot_is_rejected(self):
        fw = builder.firmware_module()
        for props in ([('GpuAddon', bytes(15))], [('GpuAddon', bytes(16))] * 2):
            with self.subTest(props=props), self.assertRaisesRegex(ValueError, 'GpuAddon'):
                tree = node('device-tree', children=[node('chosen', children=[node('memory-map', props)])])
                fw.adt_with_slot(tree)

    def test_effective_store_guard_and_warm_seed(self):
        self.macos('piano-boot-args=ram', tail='data-persist=2')
        self.info['data_store'] = {'data_persist': 2, 'same_seed': True, 'kc_has_store_guard': True}
        self.check_result(1, 'uses the installed seed or has the store guard')
        self.macos('piano-boot-args=ram', guard=True, tail='data-persist=2')
        self.check_result(0, 'PASS: 0 failure(s)')
        self.info['data_store']['data_persist'] = 0
        self.check_result(1, 'boot data-persist=2 matches the build record')
        del self.info['data_store']
        self.registry.write_text(json.dumps({self.info['seed_sha256']: {}}))
        self.check_result(1, 'a warm test seed runs data-persist=0')
        self.macos('data-persist=0')
        self.check_result(0, 'PASS: 0 failure(s)')

    def test_exact_args_cannot_bypass_store_options(self):
        for arg in ('data-store-replace=1', 'data-store-flatten=1', 'data-persist=0 data-persist=2', 'data-persist'):
            with self.subTest(arg=arg), self.assertRaises(SystemExit):
                builder.exact_store_mode(arg.split())
        self.assertEqual(builder.exact_store_mode(['data-persist=2']), '2')

    def test_replacement_must_be_recorded(self):
        self.macos('data-persist=2 data-store-replace=1', guard=True)
        self.info['data_store'] = {'data_persist': 2}
        self.check_result(1, 'replacement or flattening requires the recorded guarded mode')
        self.info['data_store']['replace'] = '1'
        self.check_result(0, 'PASS: 0 failure(s)')
    def pool_adt(self):
        """The ADT of a pool unit: /chosen root-matching names PianoOS and owner-systemos-uuid the upper volume."""
        root = (b'<dict><key>IOProviderClass</key><string>IOMedia</string><key>IOPropertyMatch</key><dict><key>UUID</key><string>'
                + POOL_ROOT + b'</string></dict></dict>')
        adt = list(vr.PAYLOADS)[1]
        props = [('root-matching', root + b'\0'), ('owner-systemos-uuid', POOL_UPPER + b'\0')]
        self.files[adt] = node('device-tree', children=[node('chosen', props, [node('memory-map')])])
        self.info['adt_sha256'] = digest(self.files[adt])

    def test_pool_only_line_needs_data_persist_two(self):
        """The 2026-12-08 pad1 images: a pool-only line with data-persist=0 (the build record says so) never reached launchd
        (NativeUfs.cpp:4427, NativeRamBlock.cpp:499) and passed this verifier. One FAIL row per XNU entry now."""
        line = 'native-ufs-root=1 panic_on_crash_disabled=1 piano-boot-guard=180 native-ufs-pool-only=1 data-persist=0 piano-usb-shell=1'
        self.macos(line)
        self.pool_adt()
        self.info['data_store'] = {'data_persist': 0, 'same_seed': False, 'kc_has_store_guard': True}
        code, output = self.verify()
        self.assertEqual(code, 1, output)
        self.assertEqual(output.count(POOL_ROW), 1, output)      # one row per XNU entry; this menu has one
        self.assertIn('(this entry: native-ufs-pool-only=1, data-persist=0; NativeUfs.cpp:4427 refuses the line and '
                      'NativeRamBlock.cpp:499 the disk: no root, launchd never runs)', output)
        self.assertTrue(output.rstrip().endswith('FAIL: 1 failure(s)'), output[-200:])
        # the bootable pool profile: data-persist=2 with the installed seed (the store resumed read-write)
        self.macos(line.replace('data-persist=0', 'data-persist=2'))
        self.pool_adt()
        self.info['data_store'] = {'data_persist': 2, 'seed_identity': 'a' * 64, 'installed_seed': 'a' * 16, 'same_seed': True}
        self.check_result(0, 'PASS: 0 failure(s)')
        # a volatile line without pool-only is not held against the rule
        self.macos('native-ufs-root=1 data-persist=0')
        self.info['data_store'] = {'data_persist': 0}
        self.check_result(0, 'PASS: 0 failure(s)')
        self.macos('native-ufs-root=1 native-ufs-pool-only=0 data-persist=0')
        self.check_result(0, 'PASS: 0 failure(s)')

    def test_windowed_root_record_checks_both_adt_properties(self):
        self.macos('native-ufs-root=1 data-persist=0')
        self.pool_adt()  # the windowed and pool profiles carry the same two properties
        root = self.root / 'root.json'
        record = {'os_volume_uuid': POOL_ROOT.decode().lower(), 'systemos_volume_uuid': POOL_UPPER.decode()}
        root.write_text(json.dumps(record))
        self.check_result(0, 'the ADT volume UUIDs match the selected root record', '--root-record', root)
        for key in record:
            with self.subTest(key=key):
                root.write_text(json.dumps(dict(record, **{key: vr.ROOT_27_3.decode()})))
                self.check_result(1, 'FAIL  the ADT volume UUIDs match the selected root record', '--root-record', root)
        root.write_text(json.dumps(record))
        self.macos('native-ufs-root=1 data-persist=0')
        self.check_result(1, 'invalid /chosen root-matching or owner-systemos-uuid', '--root-record', root)

    def test_pool_only_switch_in_the_adt_tail_counts(self):
        """The rule reads the merged arguments: a switch the ADT tail carries is the kernel's line too, and so is a second
        data-persist (its own row, from store_arguments)."""
        self.macos('piano-boot-args=ram native-ufs-root=1', tail='native-ufs-pool-only=1 data-persist=0')
        self.info['data_store'] = {'data_persist': 0}
        self.check_result(1, POOL_ROW)
        self.check_result(1, '(this entry: native-ufs-pool-only=1, data-persist=0;')
        self.macos('piano-boot-args=ram native-ufs-root=1 native-ufs-pool-only=1', tail='data-persist=0 data-persist=2')
        self.check_result(1, 'invalid or repeated data-persist boot argument')
        for line in ('native-ufs-root=1 native-ufs-pool-only=1 data-persist=1',
                     'native-ufs-root=1 native-ufs-pool-only=1 data-persist=2 native-ufs-pool-only=1',
                     'native-ufs-root=1 native-ufs-pool-only=2 data-persist=2',
                     'native-ufs-root=1 native-ufs-pool-only=0 native-ufs-pool-only=0 data-persist=0',
                     'native-ufs-root=1 native-ufs-pool-only=1'):
            with self.subTest(line=line):
                self.macos(line)
                if 'native-ufs-pool-only=1' in line:
                    self.pool_adt()      # the menu text names the switch: the verifier asks for the pool's root UUIDs too
                self.info['data_store'] = {'data_persist': 0}
                self.check_result(1, POOL_ROW)

    def test_pool_only_words(self):
        self.assertEqual(vr.pool_only_words('native-ufs-root=1 data-persist=0'), [])
        self.assertEqual(vr.pool_only_words('native-ufs-root=1 native-ufs-pool-only=0 data-persist=0'), [])
        self.assertEqual(vr.pool_only_words('native-ufs-root=1 native-ufs-pool-only=1 data-persist=2'), ['native-ufs-pool-only=1'])
        self.assertEqual(vr.pool_only_words('native-ufs-pool-only=0 native-ufs-pool-only=0'), ['native-ufs-pool-only=0'] * 2)


POOL_REFUSED = [
    'native-ufs-root=1 native-ufs-pool-only=1 data-persist=0',      # the 2026-12-08 recipes
    'native-ufs-root=1 native-ufs-pool-only=1 data-persist=1',
    'native-ufs-root=1 native-ufs-pool-only=1',                      # no data-persist: NativeUfs needs the argument once
    'native-ufs-root=1 native-ufs-pool-only=1 data-persist=0 data-persist=2',
    'native-ufs-root=1 native-ufs-pool-only=1 data-persist=2 native-ufs-pool-only=1',
    'native-ufs-root=1 native-ufs-pool-only=2 data-persist=2',
    'native-ufs-root=1 native-ufs-pool-only=0 native-ufs-pool-only=0 data-persist=0',
]


class PoolOnlyPreflight(unittest.TestCase):
    """build-ram-images.py's preflight on the merged kernel arguments of both XNU entries: the refused and the accepted profiles,
    through macos_payload itself (a tiny ADT, the installed pool's 32-byte seed, a KC carrying the strings the builder looks for, a
    stub FAT writer)."""

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        ba = builder.boot_args_module()
        self.identity = builder.persist_common().seed_info(POOL_SEED)['identity_sha256']
        self.assertEqual(self.identity[:16], '697eadd161b5031f')   # the installed pool seed (TRIPLE-OS-DISK-ARCHITECTURE.md 5.1)
        self.fixtures = {'kc': b'fixture KC\0data-store-replace\0(data-store-lba source=%s)\0macos_data\0' + ba.KC_MARKER + b'\0'
                         + ba.MERGED_SYSCTL_MARKER + b'\0',
                         'trust': b'fixture trust', 'seed': POOL_SEED, 'adt': ba.tiny_adt()}
        for patcher in (patch.dict(os.environ, {k: v for k, v in os.environ.items() if not k.startswith('PIANO_')}, clear=True),
                        patch.object(builder, 'K27_ARGS', ['debug=0x14e', 'native-ufs-root=1', 'native-ufs-diagnostics=1',
                                                           'data-persist=2', 'piano-reset-after=45', 'piano-reset-to=bootloader']),
                        patch.object(builder, 'payload', self.payload)):
            patcher.start()
            self.addCleanup(patcher.stop)
        self.menu = None
        self.builds = 0

    def payload(self, stage, image, label, size_mib):
        self.adt = (stage / 'EFI/UniXNU/Payloads/kernel.macho.adt').read_bytes()
        self.menu = (stage / 'EFI/UniXNU/unixnu.toml').read_text()
        image.write_bytes(b'fixture FAT')

    def build(self, exact=None, extra=None, persist=None, installed=None, long_line=False, adt=None):
        """(the macOS image record, the menu text) of macos_payload on the fixtures, in a fresh work directory; SystemExit when
        the builder refuses. LONG_LINE adds piano-* arguments enough to move part of the line into the ADT tail (k27 0066), as
        every real image has. ADT replaces the input ADT."""
        self.menu = None
        self.builds += 1
        work = self.root / f'build{self.builds}'
        work.mkdir()
        files = {name: work / name for name in ('kc', 'trust', 'seed', 'adt')}
        for name, path in files.items():
            path.write_bytes(self.fixtures[name] if name != 'adt' or adt is None else adt)
        for key, value in (('PIANO_EXACT_ARGS', exact), ('PIANO_EXTRA_ARGS', extra), ('PIANO_DATA_PERSIST', persist),
                           ('PIANO_INSTALLED_SEED', installed)):
            os.environ.pop(key, None)                      # every profile starts without the previous one's variables
            if value is not None:
                os.environ[key] = value
        if long_line:
            with patch.object(builder, 'K27_ARGS', [*builder.K27_ARGS, *[f'piano-test-{n}=1' for n in range(80)]]):
                return self.pack(work)
        return self.pack(work)

    def pack(self, work):
        with contextlib.redirect_stderr(io.StringIO()):
            image, record = builder.macos_payload(work, work / 'kc', work / 'trust', work / 'seed', work / 'adt', 1781280000)
        return record, self.menu

    def refused(self, **profile):
        with self.assertRaises(SystemExit) as caught:
            self.build(**profile)
        text = str(caught.exception)
        self.assertIn('NativeUfs.cpp:4427', text)
        self.assertIn('pool-only requires native-ufs-root=1, a macos_data or linux_data store and data-persist=2', text)
        self.assertIn('NativeRamBlock.cpp:499', text)
        self.assertIn('launchd never runs', text)
        self.assertIsNone(self.menu, 'refused before the menu is written')
        return text

    def test_cdsp_ab_menu_resolves_both_settings_from_one_adt(self):
        with patch.dict(os.environ, {'PIANO_CDSP_AB': '1'}):
            record, menu = self.build(extra='piano-cdsp=1 piano-fastrpc=1 piano-cdsp-delay=30',
                                      persist='0', long_line=True)
        ba = builder.boot_args_module()
        entries = {e['id']: e for e in builder.persist_common().toml_loads(menu)['entry']}
        off = ba.merged(entries['macos-8cpu']['args'], self.adt)[0].split()
        on = ba.merged(entries['macos-cdsp']['args'], self.adt)[0].split()
        self.assertIn('piano-cdsp=0', off)
        self.assertIn('piano-cdsp=1', on)
        self.assertIn('piano-cdsp-delay=30', on)
        self.assertNotIn('piano-fastrpc=1', on)
        self.assertEqual(sorted(a for a in off if ba.name_of(a) not in {'piano-cdsp', ba.PROP}),
                         sorted(a for a in on if ba.name_of(a) not in {'piano-cdsp', ba.PROP}))
        self.assertEqual(entries['macos-cdsp']['path'], entries['macos-8cpu']['path'])
        self.assertEqual(record['cdsp_ab']['boot_args'].split(), on)

    def test_the_rule_is_nativeufs_gate(self):
        for line in POOL_REFUSED:
            with self.subTest(line=line):
                self.assertEqual(builder.pool_only_line(line.split()), 'refused')
        self.assertEqual(builder.pool_only_line('native-ufs-root=1 native-ufs-pool-only=1 data-persist=2'.split()), 'ok')
        for line in ('native-ufs-root=1 data-persist=0', 'native-ufs-root=1 native-ufs-pool-only=0 data-persist=0', 'debug=0x14e'):
            with self.subTest(line=line):
                self.assertEqual(builder.pool_only_line(line.split()), 'off')

    def test_preflight_names_the_entries(self):
        lines = {'macos-8cpu': 'native-ufs-root=1 data-persist=0 native-ufs-pool-only=1',
                 'macos-1cpu': 'native-ufs-root=1 native-ufs-pool-only=1 cpus=1', 'tools': 'reset=1'}
        with self.assertRaises(SystemExit) as caught:
            builder.pool_only_preflight(lines)
        text = str(caught.exception)
        self.assertIn('  macos-8cpu: data-persist=0 native-ufs-pool-only=1\n  macos-1cpu: native-ufs-pool-only=1\n', text)
        builder.pool_only_preflight({'macos-8cpu': 'native-ufs-root=1 native-ufs-pool-only=1 data-persist=2 sheng-smp=1 smp=1',
                                     'macos-1cpu': 'native-ufs-root=1 native-ufs-pool-only=1 data-persist=2 cpus=1'})
        builder.pool_only_preflight({'macos-8cpu': 'native-ufs-root=1 data-persist=0'})

    def test_volatile_pool_profiles_are_refused(self):
        """w49-r5u9p scripts/package-ram.sh (PIANO_EXTRA_ARGS with native-ufs-pool-only=1, PIANO_DATA_PERSIST=0, the full default
        line and its ADT tail) and w49-r5u9q scripts/package-ram-q.sh (PIANO_EXACT_ARGS = the installed line with data-persist=0)."""
        text = self.refused(extra='native-ufs-pool-only=1 piano-usb=2 piano-usb-net=1', persist='0', long_line=True)
        self.assertIn('macos-8cpu: data-persist=0 native-ufs-pool-only=1', text)
        exact = ('native-ufs-root=1 panic_on_crash_disabled=1 piano-boot-guard=180 data-persist=0 sheng-smp=1 smp=1 '
                 'native-ufs-pool-only=1 piano-usb-shell=1 piano-sleep=1')
        text = self.refused(exact=exact, persist='0')
        self.assertEqual(text.splitlines()[1:3], ['  macos-1cpu: native-ufs-pool-only=1 data-persist=0',
                                                 '  macos-8cpu: native-ufs-pool-only=1 data-persist=0'])
        self.refused(exact=exact)                 # PIANO_DATA_PERSIST unset: the line's own mode
        self.refused(extra='native-ufs-pool-only=1', persist='1')

    def test_switch_in_the_adt_tail_is_the_kernel_line(self):
        """The preflight reads the merged arguments: a short line leaves the input ADT's own /chosen/piano-boot-args (the set k27 0066
        appends without a selector) alone, and a native-ufs-pool-only there is as refused as one on the loader line."""
        ba = builder.boot_args_module()
        self.refused(exact='native-ufs-root=1 data-persist=0 piano-usb-shell=1',
                     adt=ba.with_set(ba.tiny_adt(), None, ['native-ufs-pool-only=1']))

    def test_bootable_profiles_are_built(self):
        """Accepted: the pool line with data-persist=2 and the installed seed (the owner's store resumed read-write: the only
        line that reaches launchd on the pool layout), and volatile lines without pool-only."""
        record, menu = self.build(exact='native-ufs-root=1 piano-boot-guard=180 native-ufs-pool-only=1 data-persist=2 '
                                       'piano-usb-shell=1 sheng-smp=1 smp=1', installed=self.identity)
        self.assertEqual((record['data_store']['data_persist'], record['data_store']['same_seed']), (2, True))
        self.assertIn(' native-ufs-pool-only=1 piano-usb-shell=1 data-persist=2 sheng-smp=1 smp=1', record['cmdline_8cpu'])
        self.assertEqual(menu.count('args = "'), 2)
        record, menu = self.build(extra='piano-test-extra=1', persist='0', long_line=True)   # piano-usb-shell is a merged reader: check_userland's
        self.assertEqual(record['data_store']['data_persist'], 0)
        self.assertNotIn('native-ufs-pool-only', record['boot_args']['boot_args_8cpu'])
        self.assertEqual(menu.count('args = "'), 2)
        record, menu = self.build(extra='native-ufs-pool-only=0 piano-usb-shell=1', persist='0')
        self.assertEqual(record['data_store']['data_persist'], 0)


if __name__ == '__main__':
    unittest.main()
