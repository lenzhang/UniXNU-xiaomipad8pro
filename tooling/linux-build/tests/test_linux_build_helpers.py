#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for the Linux build helpers ported from Snapdragon8Elite-Hackintosh (MIT):
sign_macho_4k.py, extract-macos-sdk.py, standalone_trust.py, gpt-layout.py and deploy-esp-multiboot.py.
No network, no Docker, no Mac and no build output; run with unittest from the repository root:

    python3 -m unittest tooling/linux-build/tests/test_linux_build_helpers.py -v
"""
import hashlib
import importlib.machinery
import importlib.util
import json
import lzma
import os
import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

TOOLING = Path(__file__).resolve().parents[1]
REPO = TOOLING.parents[1]
if str(TOOLING) not in sys.path:
    sys.path.insert(0, str(TOOLING))

import trust_gate  # noqa: E402


def load(name, filename=None):
    """A hyphenated script of tooling/linux-build as a module."""
    if filename is None:
        filename = name if (TOOLING / name).is_file() else name + '.py'
    loader = importlib.machinery.SourceFileLoader(name.replace('-', '_'), str(TOOLING / filename))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


sign4k = load('sign-macho-4k', 'sign_macho_4k.py')
extract_sdk = load('extract-macos-sdk')
standalone_trust = load('standalone-trust', 'standalone_trust.py')
gpt_layout = load('gpt-layout')
deploy = load('deploy-esp-multiboot')


def make_macho(filetype=2):
    """A minimal 64-bit little-endian Mach-O with __TEXT, __LINKEDIT and header padding."""
    seg_size = 72
    header = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, filetype, 2, 2 * seg_size, 0, 0)
    text = struct.pack('<2I16s4Q4I', 0x19, seg_size, b'__TEXT'.ljust(16, b'\0'),
                       0x100000000, 0x4000, 0, 0x1000, 5, 5, 0, 0)
    linkedit = struct.pack('<2I16s4Q4I', 0x19, seg_size, b'__LINKEDIT'.ljust(16, b'\0'),
                           0x100004000, 0x4000, 0x1000, 0, 3, 3, 0, 0)
    return header + text + linkedit + b'\0' * (0x1000 - 32 - 2 * seg_size) + b'piano-code-page'


class SignMacho4KTests(unittest.TestCase):
    def test_signs_and_verifies_4k_pages_with_entitlements(self):
        raw = make_macho()
        entitlements = {'com.example.key': True, 'com.example.count': 3,
                        'com.example.list': ['a', 'b']}
        signed, cdhash = sign4k.sign_macho_4k(raw, 'com.example.tool', info_plist=b'<plist/>',
                                              entitlements=entitlements)
        self.assertEqual(len(cdhash), 40)
        meta = sign4k.verify_macho_4k(signed, info_plist=b'<plist/>')
        self.assertEqual(meta['page_size'], 4096)
        self.assertEqual(meta['identifier'], 'com.example.tool')
        self.assertEqual(meta['cdhash'], cdhash)
        self.assertTrue(meta['flags'] & sign4k.CS_ADHOC)
        self.assertEqual(meta['entitlements'], entitlements)
        self.assertEqual(meta['slots'], sorted([0, 2, 5, 7, 0x10000]))
        self.assertEqual(signed[:4], b'\xcf\xfa\xed\xfe')

    def test_changed_code_page_fails_verification(self):
        signed, _ = sign4k.sign_macho_4k(make_macho(), 'com.example.tool')
        sign4k.verify_macho_4k(signed)
        broken = bytearray(signed)
        broken[0x1000] ^= 0x01
        with self.assertRaises(ValueError):
            sign4k.verify_macho_4k(bytes(broken))

    def test_preserve_from_keeps_entitlements_and_identifier(self):
        raw = make_macho()
        entitlements = {'com.example.key': True}
        first, _ = sign4k.sign_macho_4k(raw, 'com.example.tool', entitlements=entitlements)
        second, _ = sign4k.sign_macho_4k(raw, preserve_from=first)
        meta = sign4k.verify_macho_4k(second)
        self.assertEqual(meta['identifier'], 'com.example.tool')
        self.assertEqual(meta['entitlements'], entitlements)

    def test_cli_verify_prints_cdhash(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'tool'
            path.write_bytes(make_macho())
            result = subprocess.run([sys.executable, str(TOOLING / 'sign_macho_4k.py'), str(path),
                                     '--identifier', 'com.example.cli', '--cdhash'],
                                    capture_output=True, text=True, check=True)
            cdhash = result.stdout.strip()
            self.assertEqual(len(cdhash), 40)
            verify = subprocess.run([sys.executable, str(TOOLING / 'sign_macho_4k.py'), str(path),
                                     '--verify', '--cdhash'], capture_output=True, text=True, check=True)
            self.assertEqual(verify.stdout.strip(), cdhash)

    def test_der_entitlements_round_trip(self):
        value = {'flag': True, 'zero': 0, 'neg': -2, 'bytes': b'\x01\x02', 'nested': {'k': ['x', 7]}}
        encoded = sign4k.encode_der_entitlements(value)
        self.assertEqual(sign4k.decode_der_entitlements(encoded), value)
        self.assertEqual(sign4k.encode_der_entitlements(sign4k.decode_der_entitlements(encoded)), encoded)


def odc(name, mode, data=b'', nlink=1, dev=0, ino=1):
    """One odc-format CPIO entry (76-byte header, NUL-terminated name, data)."""
    raw_name = name.encode() + b'\0'
    header = (b'070707' + f'{dev:06o}{ino:06o}{mode:06o}000000000000{nlink:06o}000000'
              f'00000000000{len(raw_name):06o}{len(data):011o}'.encode())
    assert len(header) == 76, len(header)
    return header + raw_name + data


def make_sdk_pkg():
    sdk = './Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk'
    setting = b'{"DisplayName":"MacOSX 26.1","Version":"26.1"}\n'
    cpio = b''.join([
        odc(sdk, 0o040755),
        odc(f'{sdk}/SDKSettings.json', 0o100644, setting),
        odc(f'{sdk}/usr', 0o040755),
        odc(f'{sdk}/usr/include', 0o040755),
        odc(f'{sdk}/usr/include/stdio.h', 0o100644, b'#pragma once\n'),
        odc(f'{sdk}/usr/include/link.h', 0o120777, b'stdio.h'),
        odc('TRAILER!!!', 0, b''),
    ])
    packed = lzma.compress(cpio, format=lzma.FORMAT_XZ)
    payload = b'pbzx' + struct.pack('>Q', 0x1000000) + struct.pack('>QQ', len(cpio), len(packed)) + packed
    toc = ('<xar TOC="1"><toc><file><name>CLTools_SDK_macOS26.pkg</name><type>directory</type>'
           '<file><name>Payload</name><data>'
           f'<offset>0</offset><length>{len(payload)}</length><size>{len(payload)}</size>'
           '<encoding style="application/octet-stream"/></data></file></file></toc></xar>')
    packed_toc = zlib.compress(toc.encode())
    return b'xar!' + struct.pack('>HHQQI', 28, 1, len(packed_toc), len(toc.encode()), 4) + packed_toc + payload


class ExtractMacosSdkTests(unittest.TestCase):
    def test_extracts_sdk_and_creates_canonical_symlink(self):
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp) / 'CLTools.pkg'
            pkg.write_bytes(make_sdk_pkg())
            out = Path(tmp) / 'sdks'
            result = subprocess.run([sys.executable, str(TOOLING / 'extract-macos-sdk.py'), str(pkg),
                                     '--out', str(out), '--jobs', '1'],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            sdk = out / 'MacOSX26.1.sdk'
            self.assertEqual((sdk / 'SDKSettings.json').read_text(), '{"DisplayName":"MacOSX 26.1","Version":"26.1"}\n')
            self.assertEqual((sdk / 'usr/include/stdio.h').read_text(), '#pragma once\n')
            self.assertEqual(os.readlink(sdk / 'usr/include/link.h'), 'stdio.h')
            self.assertTrue((out / 'MacOSX.sdk').is_symlink())
            self.assertEqual(os.readlink(out / 'MacOSX.sdk'), 'MacOSX26.1.sdk')

    def test_dry_run_lists_sdk_payload(self):
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp) / 'CLTools.pkg'
            pkg.write_bytes(make_sdk_pkg())
            result = subprocess.run([sys.executable, str(TOOLING / 'extract-macos-sdk.py'), str(pkg),
                                     '--out', str(Path(tmp) / 'sdks'), '--dry-run', '--json'],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            summary = json.loads(result.stdout)
            self.assertEqual(len(summary['payloads']), 1)
            self.assertTrue(summary['payloads'][0]['path'].endswith('Payload'))

    def test_cdn_selection_prefers_nmos_tier_and_newest(self):
        catalog = {'Products': {
            '001': {'PostDate': '2026-03-01T00:00:00Z',
                    'Packages': [{'URL': 'https://swcdn.apple.com/a/CLTools_SDK_macOS26.pkg', 'Size': '5'}]},
            '002': {'PostDate': '2026-01-01T00:00:00Z',
                    'Packages': [{'URL': 'https://swcdn.apple.com/b/CLTools_macOSLMOS_SDK.pkg', 'Size': '10'}]},
            '003': {'PostDate': '2026-02-01T00:00:00Z',
                    'Packages': [{'URL': 'https://swcdn.apple.com/c/CLTools_macOSNMOS_SDK.pkg', 'Size': '20'}]},
            '004': {'PostDate': '2026-02-01T00:00:00Z',
                    'Packages': [{'URL': 'https://evil.example/d/CLTools_macOSNMOS_SDK.pkg', 'Size': '99'}]},
        }}
        selected = extract_sdk.select_apple_cdn_sdk_pkg(catalog)
        self.assertEqual(selected['filename'], 'CLTools_macOSNMOS_SDK.pkg')
        self.assertEqual(selected['size'], 20)
        self.assertEqual(selected['product_id'], '003')
        self.assertFalse(extract_sdk._is_allowed_apple_url('http://swcdn.apple.com/x'))
        self.assertTrue(extract_sdk._is_allowed_apple_url('https://swcdn.apple.com/x'))

    def test_sdk_relpath_normalization(self):
        self.assertEqual(extract_sdk.normalize_sdk_relpath('./SDKs/MacOSX15.4.sdk/usr'),
                         'MacOSX15.4.sdk/usr')
        self.assertEqual(extract_sdk.normalize_sdk_relpath('MacOSX26.1.sdk'), 'MacOSX26.1.sdk')
        self.assertIsNone(extract_sdk.normalize_sdk_relpath('Library/bin/tool'))


def tc_module(hashes, tag='base'):
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, f'{tag}').bytes
    return struct.pack('<I16sI', 2, identifier, len(hashes)) + b''.join(
        bytes.fromhex(h) + bytes([2, 0, 0, 0]) for h in hashes)


def im4p(module):
    def tlv(tag, body):
        return bytes([tag, len(body)]) + body
    body = tlv(0x0C, b'IM4P') + tlv(0x0C, b'tc') + tlv(0x04, b'x') + tlv(0x04, module) + tlv(0x04, b'')
    return tlv(0x30, body)


def signed_macho_fixture():
    """(thin arm64 Mach-O, its CDHash) with one SHA-256 CodeDirectory (hash type 2)."""
    cd = bytearray(44)
    cd[0:4] = struct.pack('>I', 0xFADE0C02)
    cd[4:8] = struct.pack('>I', len(cd))
    cd[37] = 2
    blob = struct.pack('>III', 0xFADE0CC0, 20 + len(cd), 1) + struct.pack('>II', 0, 20) + bytes(cd)
    header = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, 2, 1, 16, 0, 0)
    command = struct.pack('<4I', 0x1D, 16, 48, len(blob))
    return header + command + blob, hashlib.sha256(bytes(cd)).hexdigest()[:40]


class StandaloneTrustTests(unittest.TestCase):
    def test_builds_own_module_plus_three_im4p_caches(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            caches = []
            expected = {}
            for index, name in enumerate(('static', 'system', 'app')):
                digest = f'{index + 1:040x}'
                expected[name] = digest
                path = tmp / f'{name}.trustcache'
                path.write_bytes(im4p(tc_module([digest], name)))
                caches.append(path)
            scan = tmp / 'shims'
            scan.mkdir()
            macho, own_digest = signed_macho_fixture()
            (scan / 'tool').write_bytes(macho)
            out = tmp / 'base.trustcache'
            result = subprocess.run([sys.executable, str(TOOLING / 'standalone_trust.py'), *map(str, caches),
                                     str(out), '--scan-dir', str(scan), '--extra-cdhash', 'f' * 40],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            bundle = out.read_bytes()
            modules = standalone_trust.unpack_bundle(bundle)
            self.assertEqual(len(modules), 4)
            self.assertEqual([struct.unpack_from('<I', m, 20)[0] for m in modules], [2, 1, 1, 1])
            trusted = trust_gate.trusted(bundle)
            for digest in (*expected.values(), own_digest, 'f' * 40):
                self.assertIn((digest, 2), trusted)
            # The own module is sorted ascending and deduplicated (reference trust_helpers rule).
            entries = [modules[0][24 + 24 * i:44 + 24 * i].hex() for i in range(2)]
            self.assertEqual(entries, sorted(entries))

    def test_without_own_hashes_keeps_only_the_three_caches(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            caches = []
            for index in range(3):
                path = tmp / f'{index}.tc'
                path.write_bytes(im4p(tc_module([f'{index + 10:040x}'])))
                caches.append(path)
            out = tmp / 'base.trustcache'
            standalone_trust.build_standalone(*caches, out)
            self.assertEqual(len(standalone_trust.unpack_bundle(out.read_bytes())), 3)

    def test_bad_inputs_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            good = tmp / 'good.tc'
            good.write_bytes(im4p(tc_module(['a' * 40])))
            bad = tmp / 'bad.tc'
            bad.write_bytes(b'not-an-im4p')
            with self.assertRaises(ValueError):
                standalone_trust.im4p_module(bad)
            with self.assertRaises(ValueError):
                standalone_trust.build_standalone(good, good, good, tmp / 'out.tc', extra_cdhashes=['xyz'])
            result = subprocess.run([sys.executable, str(TOOLING / 'standalone_trust.py'), str(bad), str(good),
                                     str(good), str(tmp / 'out.tc')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn('not an IM4P', result.stderr)


class GptLayoutTests(unittest.TestCase):
    LBA = 4096
    GIB = 1 << 30
    BASIC = 'EBD0A0A2-B9E5-4433-87C0-68B6B72699C7'
    LINUX = '0FC63DAF-8483-4772-8E79-3D69D8477DE4'
    APFS = '7C3457EF-0000-11AA-AA11-00306543ECAC'
    ESP = 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B'

    def make_gpt(self):
        lba = self.LBA
        total_blocks = 256 * self.GIB // lba
        parts = [
            ('esp', self.ESP, 2048, 2048 + (256 << 20) // lba - 1),
            ('userdata', self.BASIC, 100_000, 100_000 + 30 * self.GIB // lba - 1),
            ('linux_rootfs', self.LINUX, 8_000_000, 8_000_000 + 20 * self.GIB // lba - 1),
            ('macos', self.APFS, 14_000_000, 14_000_000 + 100 * self.GIB // lba - 1),
            ('windows', self.BASIC, 41_000_000, 41_000_000 + 50 * self.GIB // lba - 1),
        ]
        table = bytearray(128 * 128)
        for index, (name, type_guid, first, last) in enumerate(parts):
            raw = bytearray(128)
            raw[0:16] = uuid.UUID(type_guid).bytes_le
            raw[16:32] = uuid.uuid5(uuid.NAMESPACE_DNS, name).bytes_le
            struct.pack_into('<QQQ', raw, 32, first, last, 0)
            encoded = name.encode('utf-16-le')
            raw[56:56 + len(encoded)] = encoded
            table[index * 128:(index + 1) * 128] = raw
        entries_crc = zlib.crc32(table) & 0xFFFFFFFF
        header = bytearray(92)
        header[0:8] = b'EFI PART'
        struct.pack_into('<IIII', header, 8, 0x10000, 92, 0, 0)
        struct.pack_into('<QQQQ', header, 24, 1, total_blocks - 1, 34, total_blocks - 34)
        header[56:72] = uuid.UUID('11111111-2222-3333-4444-555555555555').bytes_le
        struct.pack_into('<QIII', header, 72, 2, 128, 128, entries_crc)
        struct.pack_into('<I', header, 16, zlib.crc32(header) & 0xFFFFFFFF)
        data = bytearray(2 * lba + len(table))
        data[lba:lba + 92] = header
        data[2 * lba:2 * lba + len(table)] = table
        return bytes(data)

    def test_parse_and_plan_auto_data_without_overlap(self):
        gpt = gpt_layout.parse_gpt_bytes(self.make_gpt(), lba_bytes=None)
        self.assertEqual(gpt['lba_bytes'], 4096)
        plan = gpt_layout.plan_macos_layout(
            gpt, partition_name='macos', root_bytes=26 * self.GIB, auto_data=True)
        self.assertEqual(plan['partition'], 'macos')
        self.assertEqual(plan['capacity_tier'], '256GB')
        target = next(p for p in gpt['partitions'] if p['name'] == 'macos')
        store_blocks = gpt_layout.persist_store_blocks(plan['seed_pages'], self.LBA)
        self.assertEqual(plan['store_blocks'], store_blocks)
        self.assertEqual(plan['reserve_blocks'], (1024 << 20) // self.LBA)
        self.assertEqual(plan['data_store_lba'], target['last_lba'] + 1 - plan['reserve_blocks'] - store_blocks)
        self.assertGreater(plan['data_store_lba'], plan['root_last_lba'])
        self.assertTrue(plan['persist_fits'])
        self.assertEqual(plan['PIANO_DATA_SIZE_MIB'], plan['PIANO_DATA_GIB'] * 1024)
        self.assertEqual(plan['boot_args_fragment'],
                         f'native-ufs-root-part=macos data-store-lba={plan["data_store_lba"]}')

    def test_protected_partition_is_refused_and_manual_gib_is_checked(self):
        gpt = gpt_layout.parse_gpt_bytes(self.make_gpt(), lba_bytes=4096)
        with self.assertRaises(SystemExit):
            gpt_layout.plan_macos_layout(gpt, partition_name='userdata')
        with self.assertRaises(SystemExit):
            gpt_layout.plan_macos_layout(gpt, partition_name='linux_rootfs')
        with self.assertRaises(SystemExit):
            gpt_layout.plan_macos_layout(gpt, partition_name='macos', root_bytes=26 * self.GIB, data_gib=5)
        plan = gpt_layout.plan_macos_layout(gpt, partition_name='macos', root_bytes=26 * self.GIB, data_gib=12)
        self.assertEqual(plan['PIANO_DATA_GIB'], 12)
        self.assertEqual(plan['seed_pages'], 12 * 256 * 1024)

    def test_multiboot_roles_and_wizard(self):
        gpt = gpt_layout.parse_gpt_bytes(self.make_gpt(), lba_bytes=4096)
        roles = gpt_layout.detect_multiboot_partitions(gpt)
        self.assertEqual(roles['macos']['name'], 'macos')
        self.assertEqual(roles['esp']['name'], 'esp')
        self.assertEqual(roles['linux_root']['name'], 'linux_rootfs')
        self.assertEqual(roles['windows']['name'], 'windows')
        wizard = gpt_layout.multiboot_wizard(gpt)
        self.assertTrue(wizard['read_only'])
        self.assertEqual(wizard['capacity_tier'], '256GB')
        self.assertEqual(wizard['recommended_os_count'], 3)

    def test_bad_crc_is_rejected(self):
        data = bytearray(self.make_gpt())
        data[self.LBA + 16] ^= 0xFF
        with self.assertRaises(ValueError):
            gpt_layout.parse_gpt_bytes(bytes(data), lba_bytes=4096)


class DeployEspMultibootTests(unittest.TestCase):
    def tree(self, tmp):
        tmp = Path(tmp)
        esp = tmp / 'esp'
        (esp / 'EFI/Microsoft/Boot').mkdir(parents=True)
        (esp / 'EFI/Microsoft/Boot/bootmgfw.efi').write_bytes(b'windows-loader')
        (esp / 'loader').mkdir()
        (esp / 'loader/loader.conf').write_text('untouched\n')
        linux = esp / 'Linux-yz'
        linux.mkdir()
        (linux / 'vmlinuz').write_bytes(b'linux-kernel')
        (linux / 'piano.dtb').write_bytes(b'linux-dtb')
        (linux / 'initrd').write_bytes(b'linux-initrd')
        root = esp / 'EFI/UniXNU'
        root.mkdir(parents=True)
        (root / 'unixnu.toml').write_text('old toml\n')
        (root / 'kernel.macho').write_bytes(b'old-kc')
        (root / 'kernel.macho.adt').write_bytes(b'old-adt')
        src = tmp / 'src'
        src.mkdir()
        files = {
            'kc': src / 'kc.bin', 'adt': src / 'piano.adt', 'trust': src / 'trust',
            'seed': src / 'seed.img', 'profile': tmp / 'profile.toml',
        }
        for role, data in (('kc', b'new-kc'), ('adt', b'new-adt'), ('trust', b'new-trust'), ('seed', b'new-seed')):
            files[role].write_bytes(data)
        files['profile'].write_text('format = 1\nargs = ["kt_fixed_zones=120", "piano-input=1"]\n')
        firmware = tmp / 'firmware'
        (firmware / 'PianoAudio').mkdir(parents=True)
        (firmware / 'PianoAudio/fs19xx.fsm').write_bytes(b'amp-preset')
        (firmware / 'PianoVideo').mkdir()
        (firmware / 'PianoVideo/codec.bin').write_bytes(b'video-codec')
        return esp, files, firmware

    def command(self, esp, files, firmware, *extra):
        return [sys.executable, str(TOOLING / 'deploy-esp-multiboot.py'),
                '--esp-mount', str(esp), '--kc', str(files['kc']), '--adt', str(files['adt']),
                '--trust', str(files['trust']), '--seed', str(files['seed']),
                '--profile', str(files['profile']), '--firmware-dir', str(firmware), *extra]

    def test_dry_run_plans_entries_and_writes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            esp, files, firmware = self.tree(tmp)
            result = subprocess.run(self.command(esp, files, firmware, '--keep-prev', '--dry-run'),
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            self.assertIn('entries: macos, macos-prev, android, linux, windows, fastboot', result.stdout)
            self.assertIn('dry run: nothing is written', result.stdout)
            self.assertEqual((esp / 'EFI/UniXNU/kernel.macho').read_bytes(), b'old-kc')
            self.assertEqual((esp / 'EFI/UniXNU/unixnu.toml').read_text(), 'old toml\n')
            self.assertEqual(list((esp / 'EFI/UniXNU').glob('unixnu.toml.bak-*')), [])

    def test_deploy_copies_payloads_menu_and_backup(self):
        with tempfile.TemporaryDirectory() as tmp:
            esp, files, firmware = self.tree(tmp)
            result = subprocess.run(self.command(esp, files, firmware, '--keep-prev'),
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            root = esp / 'EFI/UniXNU'
            self.assertEqual((root / 'kernel.macho').read_bytes(), b'new-kc')
            self.assertEqual((root / 'kernel.macho.adt').read_bytes(), b'new-adt')
            self.assertEqual((root / 'kernel.macho.trustcache').read_bytes(), b'new-trust')
            self.assertEqual((root / 'scratch-data.img').read_bytes(), b'new-seed')
            self.assertEqual((root / 'Payloads/previous/kernel.macho').read_bytes(), b'old-kc')
            self.assertEqual((root / 'Payloads/PianoAudio/fs19xx.fsm').read_bytes(), b'amp-preset')
            self.assertEqual((root / 'Payloads/PianoVideo/codec.bin').read_bytes(), b'video-codec')
            backups = list(root.glob('unixnu.toml.bak-*'))
            self.assertEqual(len(backups), 1)
            self.assertEqual(backups[0].read_text(), 'old toml\n')
            menu = deploy.tomllib.loads((root / 'unixnu.toml').read_text())
            self.assertEqual(menu['boot']['default'], 'macos')
            rows = menu['entry']
            self.assertEqual([row['id'] for row in rows],
                             ['macos', 'macos-prev', 'android', 'linux', 'windows', 'fastboot'])
            self.assertEqual(rows[0]['path'], 'kernel.macho')
            self.assertEqual(rows[0]['initrd'], 'scratch-data.img')
            self.assertEqual(rows[1]['path'], 'Payloads/previous/kernel.macho')
            self.assertEqual(rows[3]['path'], '../../Linux-yz/vmlinuz')
            self.assertEqual(rows[3]['initrd'], '../../Linux-yz/initrd')
            self.assertEqual(rows[4]['path'], '\\EFI\\Microsoft\\Boot\\bootmgfw.efi')
            # The protected directories are never touched.
            self.assertEqual((esp / 'EFI/Microsoft/Boot/bootmgfw.efi').read_bytes(), b'windows-loader')
            self.assertEqual((esp / 'loader/loader.conf').read_text(), 'untouched\n')

    def test_boot_args_adds_store_binding(self):
        with tempfile.TemporaryDirectory() as tmp:
            esp, files, firmware = self.tree(tmp)
            line = deploy.boot_args(files['profile'], 'macos', 12345, mem_mode='standard',
                                    split_boot_args=False)
            self.assertIn('native-ufs-root-part=macos', line)
            self.assertIn('data-persist=2', line)
            self.assertIn('data-store-lba=12345', line)
            self.assertNotIn('piano-boot-args=', line)
            plain = deploy.boot_args(files['profile'], 'macos', None, mem_mode='standard',
                                     split_boot_args=False)
            self.assertIn('data-persist=0', plain)
            self.assertIn('-noprogress', plain)
            self.assertIn('gop-keep=1', plain)

    def test_missing_payload_source_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            esp, files, firmware = self.tree(tmp)
            result = subprocess.run([sys.executable, str(TOOLING / 'deploy-esp-multiboot.py'),
                                     '--esp-mount', str(esp), '--kc', str(files['kc']),
                                     '--profile', str(files['profile'])], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('no source for adt, trust, seed', result.stderr)


if __name__ == '__main__':
    unittest.main()
