#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for the Phase 1 Linux build tooling: preflight aggregation, the lock schema,
apple_aea parsing, the trust gate coverage logic and the Mach-O scanner. No cryptography, no Docker,
no tablet and no build output are needed; run them with unittest from the repository root.

    python3 -m unittest tooling/linux-build/tests/test_linux_build_phase1.py -v
"""
import concurrent.futures
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
import tomllib
import xml.etree.ElementTree as ET
from pathlib import Path
from unittest import mock

TOOLING = Path(__file__).resolve().parents[1]
REPO = TOOLING.parents[1]
if str(TOOLING) not in sys.path:
    sys.path.insert(0, str(TOOLING))

import apple_aea  # noqa: E402
import preflight  # noqa: E402
import trust_gate  # noqa: E402

LOCK = tomllib.loads((REPO / 'pins/linux-build.lock.toml').read_text())


def trust_module(cdhash, hash_type, identifier=b'\x0f' * 16):
    return struct.pack('<I16sI', 2, identifier, 1) + bytes.fromhex(cdhash) + bytes([hash_type, 0, 0, 0])


def empty_module(identifier=b'\x0f' * 16):
    return struct.pack('<I16sI', 2, identifier, 0)


def trust_bundle(modules):
    count = len(modules)
    starts, at = [], 4 + 4 * count
    for module in modules:
        starts.append(at)
        at += len(module)
    return struct.pack(f'<{count + 1}I', count, *starts) + b''.join(modules)


def write_images(inputs, build, payloads):
    """Write the three IPSW images and the selected build's member pins document for them."""
    folder = inputs / 'apple' / build
    folder.mkdir(parents=True, exist_ok=True)
    members = []
    for name, component in (('OS.dmg', 'OS'), ('SystemOS.cryptex.dmg', 'Cryptex1,SystemOS'),
                            ('App.cryptex.dmg', 'Cryptex1,AppOS')):
        data = payloads[name]
        (folder / name).write_bytes(data)
        digest = hashlib.sha256(data).hexdigest()
        member = {'component': component, 'path': name, 'file': name, 'size': len(data), 'sha256': digest}
        if component != 'Cryptex1,AppOS':
            member['sha256'] = '0' * 64      # the encrypted member's outer pin; OS.dmg holds the decrypted image
            member['decrypted'] = {'file': name, 'size': len(data), 'sha256': digest}
        members.append(member)
    pins = inputs.parent / f'pins-{build}.json'
    pins.write_text(json.dumps({'schema': 1, 'ipsw': {'build': build}, 'members': members}))
    return pins


def super_blob(cd_blobs):
    """A compact SuperBlob holding the given CodeDirectory blobs (big-endian)."""
    total = 12 + 8 * len(cd_blobs) + sum(len(b) for b in cd_blobs)
    out = struct.pack('>III', 0xfade0cc0, total, len(cd_blobs))
    at = 12 + 8 * len(cd_blobs)
    for blob in cd_blobs:
        out += struct.pack('>II', 0, at)
        at += len(blob)
    return out + b''.join(cd_blobs)


def code_directory(algorithm):
    """A minimal CodeDirectory (>=44 bytes) with the hash algorithm byte at offset 37."""
    blob = bytearray(44)
    blob[0:4] = struct.pack('>I', 0xfade0c02)
    blob[4:8] = struct.pack('>I', len(blob))
    blob[37] = algorithm
    return bytes(blob)


class LockSchema(unittest.TestCase):
    def test_digests_and_commits_are_hex(self):
        for table in (LOCK['apfsprogs'], LOCK['linux-apfs-rw'], *LOCK['apfs_guest']['deb']):
            for key, value in table.items():
                if key.endswith('sha256'):
                    self.assertRegex(value, r'^[0-9a-f]{64}$', f'{table} {key}')
                if key == 'commit':
                    self.assertRegex(value, r'^[0-9a-f]{40}$', f'{table} {key}')

    def test_the_installer_container_tag_follows_its_recipe(self):
        recipe = hashlib.sha256((TOOLING / 'Dockerfile').read_bytes()).hexdigest()[:16]
        self.assertTrue(LOCK['container']['image'].endswith(':' + recipe))


class PreflightAggregation(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.inputs = Path(tmp.name) / 'inputs'
        self.inputs.mkdir()
        stubs = [
            mock.patch.object(preflight.shutil, 'which', return_value=None),
            mock.patch.object(preflight, 'library', return_value=False),
            mock.patch.object(preflight, 'static_busybox', return_value=None),
            mock.patch.object(preflight.platform, 'machine', return_value='x86_64'),
            mock.patch.object(preflight.os, 'access', return_value=False),
            mock.patch.object(preflight.os, 'cpu_count', return_value=12),
            # Force the cryptography import to fail regardless of what the host has installed.
            mock.patch.dict(sys.modules, {'cryptography': None}),
        ]
        for stub in stubs:
            stub.start()
            self.addCleanup(stub.stop)

    def test_every_problem_is_listed_in_one_pass(self):
        problems = preflight.check('linux', self.inputs, None, None, dry_run=True)
        categories = {category for category, _ in problems}
        self.assertEqual(categories, {'host', 'input'}, problems)
        joined = '\n'.join(problem for _, problem in problems)
        # None of these must be swallowed by an earlier failure:
        for expected in ('docker not found', 'statically linked busybox', 'libelf', '/dev/kvm',
                         'cryptography', 'OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg', 'trust bundle'):
            self.assertIn(expected, joined)

    def test_macos_dry_check_never_requires_docker_or_kvm(self):
        problems = preflight.check('macos', self.inputs, None, None, dry_run=True)
        joined = '\n'.join(p for _, p in problems)
        self.assertNotIn('docker', joined)
        self.assertNotIn('/dev/kvm', joined)
        self.assertNotIn('busybox', joined)

    def test_clean_macos_passes(self):
        pins = write_images(self.inputs, '26C5035r', {name: b'' for name in
                                                      ('OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg')})
        bundle = self.inputs / 'base.trustcache'
        bundle.write_bytes(trust_bundle([trust_module('a' * 40, 2)]))
        stubs = [mock.patch.object(preflight.shutil, 'which', return_value='/usr/bin/tool')]
        for stub in stubs:
            stub.start()
            self.addCleanup(stub.stop)
        with mock.patch.dict(os.environ, {'K273_PINS': str(pins)}):
            problems = preflight.check('macos', self.inputs, None, bundle, dry_run=True)
        self.assertEqual(problems, [])

    def test_selected_build_images_pass_when_they_match_the_pins(self):
        payloads = {'OS.dmg': b'26C91 OS', 'SystemOS.cryptex.dmg': b'26C91 SystemOS',
                    'App.cryptex.dmg': b'26C91 App'}
        pins = write_images(self.inputs, '26C91', payloads)
        bundle = self.inputs / 'base.trustcache'
        bundle.write_bytes(trust_bundle([trust_module('a' * 40, 2)]))
        with mock.patch.object(preflight.shutil, 'which', return_value='/usr/bin/tool'), \
                mock.patch.dict(os.environ, {'K273_PINS': str(pins)}):
            self.assertEqual(preflight.apple_dir(), 'apple/26C91')
            self.assertEqual(preflight.check('macos', self.inputs, None, bundle, dry_run=True), [])

    def test_wrong_build_image_is_rejected_before_apfs_or_trust(self):
        """Regression (REVIEW-full-capability-1227 finding 1): a valid image of another build must not
        be combined with the selected build; the three images are checked against the selected pins."""
        payloads = {'OS.dmg': b'26C91 OS', 'SystemOS.cryptex.dmg': b'26C91 SystemOS',
                    'App.cryptex.dmg': b'26C91 App'}
        pins = write_images(self.inputs, '26C91', payloads)
        bundle = self.inputs / 'base.trustcache'
        bundle.write_bytes(trust_bundle([trust_module('a' * 40, 2)]))
        with mock.patch.object(preflight.shutil, 'which', return_value='/usr/bin/tool'), \
                mock.patch.dict(os.environ, {'K273_PINS': str(pins)}):
            (self.inputs / 'apple/26C91/OS.dmg').write_bytes(b'26C5035r OS')
            problems = preflight.check('macos', self.inputs, None, bundle, dry_run=True)
            self.assertEqual([category for category, _ in problems], ['input'])
            self.assertIn('apple/26C91/OS.dmg', problems[0][1])
            self.assertIn('26C91', problems[0][1])
            self.assertIn(hashlib.sha256(b'26C5035r OS').hexdigest(), problems[0][1])
            # Decrypted members use decrypted.sha256 (the outer pin is '0' * 64 above); App uses its plain pin.
            (self.inputs / 'apple/26C91/SystemOS.cryptex.dmg').write_bytes(b'other SystemOS')
            (self.inputs / 'apple/26C91/App.cryptex.dmg').write_bytes(b'other App')
            problems = preflight.check('macos', self.inputs, None, bundle, dry_run=True)
        joined = '\n'.join(message for _, message in problems)
        for name in ('OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg'):
            self.assertIn(name, joined)
        self.assertIn(hashlib.sha256(b'other SystemOS').hexdigest(), joined)
        self.assertIn(hashlib.sha256(b'other App').hexdigest(), joined)


class PreflightCli(unittest.TestCase):
    def test_json_output_is_machine_readable(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'preflight.py'), '--inputs', tmp.name, '--json', '--dry-run'],
            capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        problems = json.loads(result.stdout)
        self.assertTrue(problems)
        for problem in problems:
            self.assertIn('category', problem)
            self.assertIn('problem', problem)



class AppleAeaTests(unittest.TestCase):
    def test_official_urls(self):
        apple_aea.official('https://updates.cdn-apple.com/2026FallFCS/x/Restore.ipsw')
        apple_aea.official('https://cdn-apple.com/keys/fcs.pem')
        for bad in ('http://cdn-apple.com/x', 'https://evil.example.com/x',
                    'https://cdn-apple.com:8443/x',
                    'https://u:p@cdn-apple.com/x'):  # privacy-scan: ok (URL userinfo, not a mailbox)
            with self.assertRaises(apple_aea.Invalid):
                apple_aea.official(bad)

    def test_metadata_entries(self):
        entries = [(b'com.apple.wkms.fcs-key-url', b'https://cdn-apple.com/keys/fcs.pem'),
                   (b'com.apple.wkms.fcs-response', b'{"enc-request":"abc","wrapped-key":"def"}')]
        auth = b''.join(struct.pack('<I', 4 + len(k) + 1 + len(v)) + k + b'\0' + v for k, v in entries)
        path = self.write(b'AEA1' + struct.pack('<II', 1, len(auth)) + auth + b'0' * 32)
        profile, size, values = apple_aea.metadata(path)
        self.assertEqual(profile, 1)
        self.assertEqual(values['com.apple.wkms.fcs-key-url'], b'https://cdn-apple.com/keys/fcs.pem')

    def test_metadata_rejects_garbage(self):
        self.assertRaises(apple_aea.Invalid, apple_aea.metadata, self.write(b'XXXX' + struct.pack('<II', 1, 4)))
        self.assertRaises(apple_aea.Invalid, apple_aea.metadata,
                          self.write(b'AEA1' + struct.pack('<II', 1, (1 << 20) + 1)))
        self.assertRaises(apple_aea.Invalid, apple_aea.metadata,
                          self.write(b'AEA1' + struct.pack('<II', 1, 4) + b'\xff\xff\xff\xff'))

    def test_hkdf_matches_rfc5869(self):
        secret = bytes.fromhex('0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b')
        salt = bytes.fromhex('000102030405060708090a0b0c')
        info = bytes.fromhex('f0f1f2f3f4f5f6f7f8f9')
        okm = apple_aea._hkdf(secret, salt, info, 42).hex()
        # RFC 5869 A.1 test case 1 (SHA-256, L=42); cross-checked against `openssl kdf`.
        self.assertEqual(okm, '3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865')

    def test_labeled_expand_length(self):
        out = apple_aea._labeled_expand(apple_aea._KEM, b'p' * 32, b'key', b'info', 32)
        self.assertEqual(len(out), 32)

    def test_unsupported_profile_is_rejected_before_lzfse(self):
        auth = struct.pack('<I', 7) + b'k\0v'
        path = self.write(b'AEA1' + struct.pack('<II', 3, len(auth)) + auth)
        with self.assertRaises(apple_aea.Invalid):
            apple_aea.decrypt(path, self.write(b''), b'k' * 32)

    def test_zero_blocks_zero_a_reused_output_window(self):
        """Regression (weekly review #8, c5308cbb): a zero plaintext block over a pre-populated nonzero
        output file must zero that range (never skip over stale bytes)."""
        window = apple_aea.ZERO_BLOCK * 2
        offset = 4096
        target = self.write(b'\xff' * (offset + window))
        zero_block = bytes(apple_aea.ZERO_BLOCK)
        plain = zero_block + b'\xab' * apple_aea.ZERO_BLOCK
        future = concurrent.futures.Future()
        future.set_result(plain)
        with open(target, 'r+b') as out:
            done = apple_aea._drain([(future, len(plain))], out, offset, 0)
        self.assertEqual(done, len(plain))
        raw = target.read_bytes()
        self.assertEqual(raw[:offset], b'\xff' * offset)      # outside the window untouched
        self.assertEqual(raw[offset:], zero_block + plain[apple_aea.ZERO_BLOCK:])
        # The same replay with the old skip-the-zero-block drain kept the stale 0xff block.

    def test_reported_digest_is_of_the_actual_file_window(self):
        """Regression (weekly review #8): the digest must be read back from the written file window,
        so it matches the file bytes even when stale data was overwritten."""
        window = 4096
        offset = 1024
        data = bytes(range(256)) * 16
        target = self.write(b'\xee' * (offset + window))
        with open(target, 'r+b') as out:
            out.seek(offset)
            out.write(data)
            out.flush()
            digest = apple_aea._window_digest(out, offset, window)
        self.assertEqual(digest.hexdigest(), hashlib.sha256(data).hexdigest())
        with open(target, 'rb') as stream:
            stream.seek(offset)
            self.assertEqual(hashlib.sha256(stream.read(window)).hexdigest(), digest.hexdigest())

    def test_a_page_that_is_right_in_memory_only_shows_in_the_digest(self):
        """forget_pages stands for a storage that holds another page than the memory does (W-517)."""
        data = bytes(range(256)) * 64
        target = self.write(data)
        with open(target, 'r+b') as out, mock.patch.multiple(
                apple_aea, READ_BACK=4096, forget_pages=lambda fd: os.pwrite(fd, b'\xff' * 4096, 8192)):
            digest = apple_aea._window_digest(out, 0, len(data))
        self.assertEqual(digest.hexdigest(), hashlib.sha256(data[:8192] + b'\xff' * 4096 + data[12288:]).hexdigest())

    def test_window_digest_refuses_a_short_window(self):
        target = self.write(b'\x01' * 16)
        with open(target, 'r+b') as out:
            with self.assertRaises(apple_aea.Invalid):
                apple_aea._window_digest(out, 0, 32)

    def test_output_open_allows_the_digest_readback(self):
        """Regression (weekly review #8 follow-up): decrypt's output fd must be read-write — the digest
        readback reads the written window through the same fd (an O_WRONLY open dies with EBADF)."""
        target = self.write(b'payload')
        with apple_aea._open_output(target) as out:
            self.assertEqual(out.read(7), b'payload')
            out.seek(0)
            self.assertEqual(apple_aea._window_digest(out, 0, 7).hexdigest(),
                             hashlib.sha256(b'payload').hexdigest())

    def test_koly_trailer(self):
        xml = (b'<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict>'
               b'<key>blk-size</key><integer>131072</integer>'
               b'<key>checksum-type</key><integer>2</integer></dict></plist>')
        trailer = b'koly' + struct.pack('<II', 1, 512) + struct.pack('<Q', 4096) + xml
        trailer = trailer + b'\0' * (512 - len(trailer))
        path = self.write(b'\0' * 4096 + trailer)
        info = apple_aea.koly(path)
        self.assertEqual(info['data_fork_size'], 4096)
        self.assertEqual(info['plist']['blk-size'], 131072)

    def test_koly_rejects_non_udif(self):
        self.assertRaises(apple_aea.Invalid, apple_aea.koly, self.write(b'\0' * 600))
        bad = b'xxxx' + b'\0' * 508
        self.assertRaises(apple_aea.Invalid, apple_aea.koly, self.write(b'\0' * 1024 + bad))

    def write(self, data):
        tmp = tempfile.NamedTemporaryFile(delete=False)
        self.addCleanup(lambda: __import__('os').unlink(tmp.name))
        tmp.write(data)
        tmp.close()
        return Path(tmp.name)

    def test_cli_metadata(self):
        path = self.write(b'AEA1' + struct.pack('<II', 1, 0))
        result = subprocess.run([sys.executable, str(TOOLING / 'apple_aea.py'), 'metadata', str(path)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['profile'], 1)


class TrustGateTests(unittest.TestCase):
    def records(self, *specs):
        out = []
        for path, cpu, sub, kind, cdhash, hash_type in specs:
            out.append(dict(path=path, cpu=cpu, subtype=sub, filetype=kind,
                            hash_type=hash_type or 0, cdhash=cdhash))
        return out

    def test_trusted_set_and_module_check(self):
        bundle = trust_bundle([trust_module('a' * 40, 2), trust_module('b' * 40, 3)])
        self.assertEqual(trust_gate.trusted(bundle), {('a' * 40, 2), ('b' * 40, 3)})
        self.assertRaises(ValueError, trust_gate.check_module, b'\x02' + b'\0' * 8, 'broken')

    def test_signable_records_exclusions(self):
        records = self.records(
            ('/image/OS/usr/bin/app', 0x100000c, 0, 2, 'a' * 40, 2),
            ('/image/OS/usr/bin/plain', 0x100000c, 0, 2, None, 0),
            ('/image/OS/System/Library/Kernels/kernel', 0x100000c, 0x40000000, 6, None, 0),
            ('/image/OS/GPU/shader', 0x1000013, 0, 13, None, 0),
            ('/image/OS/usr/bin/app', 7, 3, 2, None, 0),
        )
        checked, excluded = trust_gate.signable_records(records)
        # The signed ARM64 slice is checked, the unsigned one must not be excluded; three exclusions.
        self.assertEqual([r['path'] for r in checked],
                         ['/image/OS/usr/bin/app', '/image/OS/usr/bin/plain'])
        self.assertEqual(len(excluded), 3)
        reasons = {r['reason'] for r in excluded}
        self.assertIn('MH_GPU_EXECUTE shader (GPU ISA)', reasons)
        self.assertIn('boot kernel image (IMG4 authentication, no AMFI CodeDirectory)', reasons)
        self.assertIn('unselected x86 FAT slice; signed ARM64 slice checked', reasons)

    def test_make_trust_adds_new_entries(self):
        base = trust_bundle([trust_module('a' * 40, 2)])
        records = self.records(('/p/app', 0x100000c, 0, 2, 'a' * 40, 2),
                               ('/p/new', 0x100000c, 0, 2, 'c' * 40, 2))
        bundle = trust_gate.make_trust(records, base)
        layers = trust_gate.modules(bundle)
        self.assertEqual(len(layers), 2)
        trusted = trust_gate.trusted(bundle)
        self.assertEqual(trusted, {('a' * 40, 2), ('c' * 40, 2)})

    def test_make_trust_rejects_unsigned(self):
        base = trust_bundle([trust_module('a' * 40, 2)])
        records = self.records(('/p/app', 0x100000c, 0, 2, None, 0))
        with self.assertRaises(ValueError):
            trust_gate.make_trust(records, base)

    def test_inventory_records_and_ranking(self):
        cd_sha256 = code_directory(2)
        cd_sha1 = code_directory(1)
        blob = super_blob([cd_sha1, cd_sha256])
        stream = b'MACHINV1' + struct.pack('<5I', 10, 0x100000c, 0, 2, len(blob)) + b'/p/app\0\0\0\0' + blob \
            + struct.pack('<5I', 0, 0, 0, 0, 0)
        records = trust_gate.inventory_records(self.write(stream))
        self.assertEqual(len(records), 1)
        best = records[0]
        # SHA-256 (rank 3) beats truncated SHA-256 (rank 2) beats SHA-1 (rank 1).
        self.assertEqual(best['hash_type'], 2)
        expect = hashlib.sha256(cd_sha256).digest()[:20].hex()
        self.assertEqual(best['cdhash'], expect)
        self.assertEqual(best['cpu'], 0x100000c)
        self.assertRaises(ValueError, trust_gate.inventory_records, self.write(b'MACHINV1'))

    def test_coverage_pass_and_fail(self):
        bundle = trust_bundle([trust_module('a' * 40, 2)])
        covered = dict(records=self.records(('/p/app', 0x100000c, 0, 2, 'a' * 40, 2)))
        missing = dict(records=self.records(('/p/app', 0x100000c, 0, 2, 'd' * 40, 2)))
        import io as _io
        with mock.patch('sys.stdout', new=_io.StringIO()) as out:
            self.assertEqual(trust_gate.coverage(covered, bundle), [])
            self.assertIn('PASS', out.getvalue())
            absent = trust_gate.coverage(missing, bundle)
            self.assertEqual([r['path'] for r in absent], ['/p/app'])
            self.assertIn('FAIL', out.getvalue())

    def write(self, data):
        tmp = tempfile.NamedTemporaryFile(delete=False)
        self.addCleanup(lambda: __import__('os').unlink(tmp.name))
        tmp.write(data)
        tmp.close()
        return Path(tmp.name)

    def test_cli_gate_exit_status(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        inv = Path(tmp.name) / 'inventory.json'
        inv.write_text(json.dumps(dict(records=self.records(('/p/app', 0x100000c, 0, 2, 'a' * 40, 2)))))
        bundle = Path(tmp.name) / 'bundle'
        bundle.write_bytes(trust_bundle([trust_module('a' * 40, 2)]))
        result = subprocess.run([sys.executable, str(TOOLING / 'trust_gate.py'),
                                 '--inventory', str(inv), '--bundle', str(bundle)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS', result.stdout)
        empty = Path(tmp.name) / 'empty'
        empty.write_bytes(trust_bundle([empty_module()]))
        result = subprocess.run([sys.executable, str(TOOLING / 'trust_gate.py'),
                                 '--inventory', str(inv), '--bundle', str(empty)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn('FAIL', result.stdout)


@unittest.skipIf(subprocess.run(['cc', '--version'], capture_output=True).returncode != 0, 'no host C compiler')
class MachoInventoryScanner(unittest.TestCase):
    def macho(self, sig):
        """A synthetic arm64 MH_EXECUTE with one LC_CODE_SIGNATURE pointing at SIG."""
        header = struct.pack('<8I', 0xfeedfacf, 0x100000c, 0, 2, 1, 16, 0x80000000, 0)
        lc = struct.pack('<4I', 0x1d, 16, 1024, len(sig))
        out = bytearray(header + lc)
        out.extend(b'\0' * (1024 - len(out)))
        out.extend(sig)
        return bytes(out)

    def test_scanner_records_match_the_python_parser(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        work = Path(tmp.name)
        binary = work / 'scanner'
        subprocess.run(['cc', '-O2', '-std=c11', str(TOOLING / 'macho_inventory.c'), '-o', str(binary)],
                       check=True, capture_output=True)
        cd = code_directory(2)
        (work / 'tree').mkdir()
        (work / 'tree/app.macho').write_bytes(self.macho(super_blob([cd])))
        (work / 'tree/readme.txt').write_text('not a Mach-O')
        result = subprocess.run([str(binary), str(work / 'tree')], capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        records = trust_gate.inventory_records(self.write(result.stdout))
        self.assertEqual(len(records), 1)
        self.assertEqual(records[0]['cdhash'], hashlib.sha256(cd).digest()[:20].hex())
        self.assertEqual(records[0]['cpu'], 0x100000c)
        self.assertEqual(records[0]['filetype'], 2)

    def write(self, data):
        tmp = tempfile.NamedTemporaryFile(delete=False)
        self.addCleanup(lambda: __import__('os').unlink(tmp.name))
        tmp.write(data)
        tmp.close()
        return Path(tmp.name)


if __name__ == '__main__':
    unittest.main(verbosity=2)

