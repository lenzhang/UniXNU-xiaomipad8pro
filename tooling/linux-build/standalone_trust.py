#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors.
# Origin: Snapdragon8Elite-Hackintosh tooling/k273/make-trust.py (--standalone) and
# tooling/k27/trust_helpers.py (cdhash/make_v2_module/check_v2_module/pack_bundle/unpack_bundle), MIT.
"""Standalone 27.3 TrustCache v2 bundle for the Linux build lane (no private 27.0.1 base bundle).

Builds the sidecar DarwinBoot consumes (u32 count, u32 offsets[count], version-2 modules): an own module
from any signed Mach-Os in --scan-dir plus --extra-cdhash values, followed by the three 27.3 IPSW IM4P
trust caches (Static, System, App). The three caches are the base the trust stage's make-trust expects;
--scan-dir is optional when the trust stage scans the final images itself.

  tooling/linux-build/standalone_trust.py STATIC.tc SYSTEM.tc APP.tc OUTPUT [--scan-dir DIR]... [--extra-cdhash HEX]...

The output has the same bundle layout as a private 27.0.1 base bundle and passes it as
`build_linux.py build --trust-bundle OUTPUT`.
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
import uuid
from pathlib import Path

LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CS_HASHTYPE_SHA256 = 2
NAMESPACE_TAG = 'unixnu-piano-k273-standalone'


def der(data: bytes, at: int):
    """Decode one DER TLV at AT; returns (tag, value, next_offset)."""
    if at + 2 > len(data):
        raise ValueError('truncated DER header')
    tag, size = data[at], data[at + 1]
    at += 2
    if size & 128:
        count = size & 127
        if count == 0 or at + count > len(data):
            raise ValueError('invalid DER long length')
        size = int.from_bytes(data[at:at + count], 'big')
        at += count
    if at + size > len(data):
        raise ValueError('DER value exceeds buffer')
    return tag, data[at:at + size], at + size


def check_v2_module(module: bytes, what: str = 'module') -> bytes:
    """A complete version-2 trust cache (24-byte header, 24 bytes per entry)."""
    if len(module) < 24:
        raise ValueError(f'{what}: truncated trust cache module ({len(module)} bytes)')
    version, _, count = struct.unpack_from('<I16sI', module, 0)
    if version != 2 or len(module) != 24 + count * 24:
        raise ValueError(f'{what}: not a complete version-2 trust cache (version={version}, count={count}, len={len(module)})')
    return module


def im4p_module(path: Path) -> bytes:
    """The TrustCache v2 module inside a 27.3 IPSW IM4P trust cache."""
    data = Path(path).read_bytes()
    try:
        tag, sequence, end = der(data, 0)
        fields, cursor = [], 0
        while cursor < len(sequence):
            kind, value, cursor = der(sequence, cursor)
            fields.append((kind, value))
    except ValueError as error:
        raise ValueError(f'{path}: not an IM4P: {error}') from None
    if tag != 0x30 or end != len(data) or not fields or fields[0][1] != b'IM4P' or len(fields) < 4:
        raise ValueError(f'{path}: not an IM4P')
    return check_v2_module(fields[3][1], str(path))


def cdhash_bytes(data: bytes, label: str = '<memory>'):
    """The 20-byte SHA-256 CDHash of a thin 64-bit little-endian signed Mach-O, or None if not Mach-O."""
    if len(data) < 32 or data[:4] != b'\xcf\xfa\xed\xfe':
        return None
    count, = struct.unpack_from('<I', data, 16)
    at = 32
    for _ in range(count):
        if at + 8 > len(data):
            raise ValueError(f'{label}: truncated Mach-O load commands')
        command, size = struct.unpack_from('<II', data, at)
        if size < 8 or at + size > len(data):
            raise ValueError(f'{label}: malformed Mach-O load command')
        if command == LC_CODE_SIGNATURE:
            offset, length = struct.unpack_from('<II', data, at + 8)
            blob = data[offset:offset + length]
            if len(blob) < 12:
                raise ValueError(f'{label}: truncated LC_CODE_SIGNATURE blob')
            magic, _, blobs = struct.unpack_from('>III', blob, 0)
            if magic != CSMAGIC_EMBEDDED_SIGNATURE:
                raise ValueError(f'{label}: no embedded signature')
            for index in range(blobs):
                if 12 + 8 * (index + 1) > len(blob):
                    break
                _, start = struct.unpack_from('>II', blob, 12 + 8 * index)
                if start + 40 > len(blob):
                    continue
                cd_magic, cd_length = struct.unpack_from('>II', blob, start)
                if cd_magic == CSMAGIC_CODEDIRECTORY and blob[start + 37] == CS_HASHTYPE_SHA256:
                    if start + cd_length > len(blob):
                        raise ValueError(f'{label}: truncated CodeDirectory')
                    return hashlib.sha256(blob[start:start + cd_length]).digest()[:20]
            raise ValueError(f'{label}: no SHA-256 CodeDirectory')
        at += size
    raise ValueError(f'{label}: Mach-O is not signed (missing LC_CODE_SIGNATURE)')


def scan_macho_cdhashes(dirs) -> list[bytes]:
    """CDHashes of the signed Mach-O files below DIRS (sorted walk, symlinks skipped)."""
    found = []
    for root in dirs:
        root = Path(root)
        if not root.is_dir():
            raise ValueError(f'--scan-dir {root}: directory not found')
        for path in sorted(root.rglob('*')):
            if not path.is_file() or path.is_symlink():
                continue
            if path.read_bytes()[:4] != b'\xcf\xfa\xed\xfe':
                continue
            digest = cdhash_bytes(path.read_bytes(), str(path))
            if digest is not None:
                found.append(digest)
    return found


def make_v2_module(hashes, namespace_tag: str = NAMESPACE_TAG) -> bytes:
    """Canonical TrustCache v2 module: deduplicated, strictly sorted ascending entries."""
    unique, seen = [], set()
    for value in hashes:
        raw = bytes.fromhex(value) if isinstance(value, str) else bytes(value)
        if len(raw) != 20:
            raise ValueError(f'CDHash must be 20 bytes, got {len(raw)}')
        if raw not in seen:
            seen.add(raw)
            unique.append(raw)
    unique.sort()
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, f'{namespace_tag}:' + ''.join(h.hex() for h in unique))
    return struct.pack('<I16sI', 2, identifier.bytes, len(unique)) + b''.join(h + bytes([2, 0, 0, 0]) for h in unique)


def pack_bundle(modules) -> bytes:
    """Pack TrustCache v2 modules into DarwinBoot's sidecar bundle."""
    modules = [check_v2_module(module, f'module {index}') for index, module in enumerate(modules)]
    offsets, cursor = [], 4 + 4 * len(modules)
    for module in modules:
        offsets.append(cursor)
        cursor += len(module)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def unpack_bundle(bundle: bytes) -> list[bytes]:
    """Unpack DarwinBoot's sidecar trust bundle into validated version-2 modules."""
    if len(bundle) < 4:
        raise ValueError('trust bundle is truncated')
    count, = struct.unpack_from('<I', bundle, 0)
    if len(bundle) < 4 + 4 * count:
        raise ValueError('trust bundle offset table is truncated')
    starts = list(struct.unpack_from(f'<{count}I', bundle, 4)) + [len(bundle)]
    return [check_v2_module(bundle[starts[i]:starts[i + 1]], f'module {i}') for i in range(count)]


def build_standalone(static_tc, system_tc, app_tc, output, *, scan_dirs=(), extra_cdhashes=()) -> bytes:
    own_hashes = list(scan_macho_cdhashes(list(scan_dirs))) if scan_dirs else []
    for value in extra_cdhashes:
        cleaned = value.strip().lower()
        if len(cleaned) != 40:
            raise ValueError(f'--extra-cdhash {value!r}: expected 40-char hex (20 bytes)')
        try:
            own_hashes.append(bytes.fromhex(cleaned))
        except ValueError:
            raise ValueError(f'--extra-cdhash {value!r}: invalid hex') from None
    ipsw = [im4p_module(path) for path in (static_tc, system_tc, app_tc)]
    modules = ([make_v2_module(own_hashes)] if own_hashes else []) + ipsw
    bundle = pack_bundle(modules)
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(bundle)
    entries = [struct.unpack_from('<I', module, 20)[0] for module in modules]
    print(f'{output}: {len(modules)} modules ({len(modules) - len(ipsw)} own, entries {entries}), '
          f'sha256 {hashlib.sha256(bundle).hexdigest()}')
    return bundle


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('static_tc', type=Path, help='27.3 StaticTrustCache IM4P')
    parser.add_argument('system_tc', type=Path, help='27.3 Cryptex1,SystemTrustCache IM4P')
    parser.add_argument('app_tc', type=Path, help='27.3 Cryptex1,AppTrustCache IM4P')
    parser.add_argument('output', type=Path, help='output sidecar trust bundle')
    parser.add_argument('--scan-dir', action='append', default=[], type=Path,
                        help='directory scanned for signed Mach-Os (own module)')
    parser.add_argument('--extra-cdhash', action='append', default=[],
                        help='additional 40-char hex CDHash for the own module')
    args = parser.parse_args(argv)
    try:
        build_standalone(args.static_tc, args.system_tc, args.app_tc, args.output,
                         scan_dirs=args.scan_dir, extra_cdhashes=args.extra_cdhash)
    except (OSError, ValueError) as error:
        print(f'standalone_trust: {error}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
