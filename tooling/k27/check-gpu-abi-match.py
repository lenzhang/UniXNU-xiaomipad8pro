#!/usr/bin/env python3
"""Refuse a kernel collection and a Metal userland that speak different A830 user-client ABIs.

The KG-d1 image (2026-12-08) paired the memory line's KC (NativeAdrenoABI.h v3: BoSetPurgeable) with the installed r5u9p NativeAdrenoMetal
bundle, whose Turnip KMD accepts only v2 (`cmp w8,#2` after Query in dw_open_connection). Every Metal open was granted and closed
at once, WindowServer found no device and aborted (the KG-d1 review note). This check reads both
sides from the finished binaries and refuses a pair that does not agree, so no image of such a pair can be built again.

What it reads
  KC       `piano-a830-uc-abi=N` (NativeAdrenoABI.h's NativeAdrenoAbiMarker, carried by PianoA830 since the one-head build).
           A KC without the marker is a legacy build: N=3 when it carries the v3 purgeable counters row ("owned-parked",
           NativeAdrenoMemory.cpp), else 2.
  Turnip   libvulkan_freedreno.dylib: the version(s) its dw_open_connection accepts, read from the code (an arm64 `cmp w8,#N` followed
           by `ccmp w0,#0,#0,ne`: the Query reply's abi_version test), and the marker when present (the two must agree).
  bridge   NativeAdrenoMetal (the plugin executable): the optional exported `_nmb_piano_purgeable_abi_N` symbol of the native Metal
           purgeable runtime (build-metal-bridge.py --piano-purgeable). The kernel/Turnip handshake does not involve this symbol:
           NativeAdrenoUserClient::query returns the ABI version and Turnip's dw_open_connection compares it. Without the export the
           Metal runtime keeps its existing purgeable fallback; an export for another ABI is a real mismatch. --allow-old-bridge remains
           accepted for command-line compatibility but no longer changes the verdict.
  header   --header: NativeAdrenoABI.h's NativeAdrenoAbiVersion enum against its marker string (the source of truth of both).
  Direct   a pure Direct bundle (no Turnip ICD; owner 12-15 Direct-first): libpiano_a830_direct.dylib and the plugin
           executable carry the userland's own `piano-a830-uc-abi=N` (the same NativeAdrenoABI.h marker the open sends); every
           marker found must be the one version the KC answers.
  scanout  the plugin executable's `piano-a830-needs-scanout=1` (DirectCommands.inc, beside the request 0x7007 it stands for): its
           WindowServer frames take a display hold only where the kernel names the surfaces the display shows. On a KC without that
           (no C string `native-adreno-scanout`: PianoA830 and NativeGopDisplay carry it since W-220) every frame would wait for its
           submission, and both sides say ABI v6: refused (W-232). A plugin without the marker never asks and passes on any KC.
           The marker is read from the executable alone, so a folder with only NativeAdrenoMetal, libpiano_a830_direct.dylib and
           Info.plist, copied from a tablet, gets the same answer.
  perfctr  optional, never a refusal: the KC's `piano-a830-perfctr=N` (A830Perfctr.cpp: NativeAdrenoMethodPerfCounters, method
           24, outside the ABI version) and the Direct dylib's `piano-a830-perfctr-client=N` (the per-pass profile). Reported
           only: a client on a KC without the method gets kIOReturnUnsupported and keeps its profile off; a KC with it and an
           old userland never sees the method.

usage: check-gpu-abi-match.py --kc KC.bin --nam NativeAdrenoMetal.bundle [--header NativeAdrenoABI.h] [--allow-old-bridge] [--quiet]
       check-gpu-abi-match.py --kc KC.bin --dylib libvulkan_freedreno.dylib [--exe NativeAdrenoMetal]
       check-gpu-abi-match.py --built-plugin NativeAdrenoMetal6.bundle   (relink-plugin.sh: the finished plugin carries the marker)
       check-gpu-abi-match.py --self-test [--legacy-kc KC --legacy-nam BUNDLE]
Exit 0 = the pair agrees, 1 = refused (the message names both versions), 2 = a binary could not be read / usage."""
import argparse
import hashlib
import importlib.util
import os
import re
import struct
import sys
import tempfile
from pathlib import Path

_PLUGIN_SPEC = importlib.util.spec_from_file_location('plugin_name', Path(__file__).with_name('plugin-name.py'))
PLUGIN_NAME = importlib.util.module_from_spec(_PLUGIN_SPEC)
_PLUGIN_SPEC.loader.exec_module(PLUGIN_NAME)

MARKER = re.compile(rb'piano-a830-uc-abi=(\d+)')
PERFCTR_KC = re.compile(rb'piano-a830-perfctr=(\d+)')
PERFCTR_CLIENT = re.compile(rb'piano-a830-perfctr-client=(\d+)')
NEEDS_SCANOUT = re.compile(rb'piano-a830-needs-scanout=(\d+)\0')
KC_SCANOUT = re.compile(rb'(?<![0-9A-Za-z_.-])native-adreno-scanout\0')
BRIDGE_SYM = re.compile(rb'_nmb_piano_purgeable_abi_(\d+)')
LEGACY_V3_EVIDENCE = b'owned-parked'
CMP_W8 = 0x7100011f          # SUBS WZR, W8, #imm12 (32-bit, no shift): imm12 in bits 10..21
CMP_W8_MASK = 0xffc003ff
CCMP_W0_NE = 0x7a401800      # CCMP W0, #0, #0, NE


class Refused(Exception):
    pass


class Unreadable(Exception):
    pass


def read(path):
    try:
        return Path(path).read_bytes()
    except OSError as error:
        raise Unreadable(f'{path}: {error}') from error


def markers(data):
    return sorted({int(m.group(1)) for m in MARKER.finditer(data)})


def kc_version(path):
    """(version, how) of the A830 user-client ABI the kernel collection answers."""
    data = read(path)
    found = markers(data)
    if len(found) > 1:
        raise Refused(f'{path}: carries more than one A830 ABI marker: {found}')
    if found:
        return found[0], 'marker'
    if LEGACY_V3_EVIDENCE in data:
        return 3, 'legacy: no marker, carries the v3 purgeable counters row'
    return 2, 'legacy: no marker, no v3 purgeable counters row'


def dylib_accepts(path):
    """(accepted versions, marker versions): what the Turnip KMD's Query test accepts, read from the code, and its marker."""
    data = read(path)
    accepted = set()
    for off in range(0, len(data) - 8, 4):
        word, nxt = struct.unpack_from('<II', data, off)
        if (word & CMP_W8_MASK) == CMP_W8 and nxt == CCMP_W0_NE:
            accepted.add((word >> 10) & 0xfff)
    return sorted(accepted), markers(data)


def bridge_runtime(path):
    return sorted({int(m.group(1)) for m in BRIDGE_SYM.finditer(read(path))})


def header_versions(path):
    try:
        abi, _, _, marker = PLUGIN_NAME.definition(path)
    except PLUGIN_NAME.DefinitionMismatch as error:
        raise Refused(f'{path}: {error}') from error
    except (OSError, ValueError) as error:
        raise Unreadable(f'{path}: {error}') from error
    return abi, int(marker.rsplit('=', 1)[1])


def check(kc, dylib, exe=None, header=None, log=None, allow_old_bridge=False):
    """Raise Refused when the pair disagrees. Returns the agreed version. log(line) gets the evidence lines."""
    log = log or (lambda line: None)
    kc_v, kc_how = kc_version(kc)
    log(f'KC     {kc}: A830 user-client ABI v{kc_v} ({kc_how})')
    accepted, d_marks = dylib_accepts(dylib)
    log(f'Turnip {dylib}: accepts v{",".join(map(str, accepted)) or "?"}' + (f', marker v{",".join(map(str, d_marks))}' if d_marks else ', no marker (legacy build)'))
    if header:
        enum, mark = header_versions(header)
        log(f'header {header}: NativeAdrenoAbiVersion {enum}, marker {mark}')
        if enum != mark:
            raise Refused(f'{header}: NativeAdrenoAbiVersion is {enum} but its marker says {mark}')
    if not accepted:
        raise Unreadable(f'{dylib}: no Query abi_version test (cmp w8,#N / ccmp w0,#0,#0,ne) found: not a Turnip darwin KMD this check knows')
    if d_marks and d_marks != accepted:
        raise Refused(f'{dylib}: its marker says v{",".join(map(str, d_marks))} but its Query test accepts v{",".join(map(str, accepted))}')
    if kc_v not in accepted:
        raise Refused(f'A830 ABI MISMATCH: the kernel collection answers user-client ABI v{kc_v} ({kc}) but the Metal userland Turnip KMD '
                      f'accepts only v{",".join(map(str, accepted))} ({dylib}): every Metal open would be closed at once and WindowServer would abort '
                      f'(KG-d1, REA-kgd1-ws-metal.md). Rebuild the NativeAdrenoMetal bundle and the KC from one head.')
    if exe:
        runtimes = bridge_runtime(exe)
        log(f'bridge {exe}: exports purgeable runtime {["_nmb_piano_purgeable_abi_%d" % r for r in runtimes] or "none"}')
        # The user-client Query handshake is only between the KC and Turnip. The bridge export opts into native Metal
        # purgeable forwarding (vkPianoSetMemoryPurgeable); without it the Metal runtime uses its existing attribute fallback.
        if kc_v >= 3 and not runtimes:
            log(f'NOTE: {exe} has no native Metal purgeable runtime; the KC/Turnip ABI still matches and the Metal fallback stays in use')
        if runtimes and kc_v not in runtimes:
            raise Refused(f'A830 ABI MISMATCH: the KC and Turnip speak ABI v{kc_v}, but {exe} exports only purgeable runtime '
                          f'{runtimes} (_nmb_piano_purgeable_abi_N). Remove the stale runtime or rebuild it for v{kc_v}; '
                          'a bridge with no purgeable runtime is valid and uses the Metal fallback.')
    return kc_v


def check_direct(kc, direct, exe=None, header=None, log=None):
    """The pure Direct bundle: the Direct dylib's marker (and the plugin's, when it carries one) against the KC. Returns the version."""
    log = log or (lambda line: None)
    kc_v, kc_how = kc_version(kc)
    log(f'KC     {kc}: A830 user-client ABI v{kc_v} ({kc_how})')
    d_marks = markers(read(direct))
    log(f'Direct {direct}: marker v{",".join(map(str, d_marks)) or "?"}')
    e_marks = markers(read(exe)) if exe else []
    if exe:
        log(f'plugin {exe}: marker ' + (f'v{",".join(map(str, e_marks))}' if e_marks else 'none'))
    if header:
        enum, mark = header_versions(header)
        log(f'header {header}: NativeAdrenoAbiVersion {enum}, marker {mark}')
        if enum != mark:
            raise Refused(f'{header}: NativeAdrenoAbiVersion is {enum} but its marker says {mark}')
    if not d_marks:
        raise Unreadable(f'{direct}: no piano-a830-uc-abi marker: not a Direct userland this check knows')
    if len(d_marks) > 1 or (e_marks and e_marks != d_marks):
        raise Refused(f'the Direct userland carries more than one A830 ABI marker: dylib {d_marks}, plugin {e_marks}')
    if d_marks[0] != kc_v:
        raise Refused(f'A830 ABI MISMATCH: the kernel collection answers user-client ABI v{kc_v} ({kc}) but the Direct userland '
                      f'speaks v{d_marks[0]} ({direct}): every Metal open would be refused and WindowServer would have no device. '
                      f'Rebuild the NativeAdrenoMetal bundle and the KC from one head.')
    log(perfctr_line(read(kc), read(direct)))
    return kc_v


def check_scanout(kc, exe, log=None):
    """Refuse a plugin that asks which surfaces the display shows (0x7007) on a KC that cannot answer."""
    log = log or (lambda line: None)
    needs = sorted({int(n) for n in NEEDS_SCANOUT.findall(read(exe))})
    knows = KC_SCANOUT.search(read(kc)) is not None
    log(f'scanout: plugin {f"needs v{chr(44).join(map(str, needs))}" if needs else "does not ask"}, '
        f'KC {"answers" if knows else "does not know shown surfaces"}')
    if needs and needs != [1]:
        raise Refused(f'{exe}: piano-a830-needs-scanout={needs}: this check knows only 1')
    if needs and not knows:
        raise Refused(f'A830 SCANOUT MISMATCH: the plugin {exe} carries piano-a830-needs-scanout=1, but the kernel collection {kc} has no '
                      '"native-adreno-scanout": it cannot say which surfaces the display shows (0x7007) and every WindowServer frame '
                      'would wait for its submission. Install this userland together with a kernel that has the W-220 half.')


def check_built_plugin(bundle):
    """The finished bundle carries the scanout marker once, in the plugin executable and in no other file."""
    exe = bundle_files(bundle)[1]
    carriers = {path: len(NEEDS_SCANOUT.findall(read(path))) for path in [exe, *sorted(p for p in Path(bundle).rglob('*') if p.is_file())]}
    if carriers.pop(exe) != 1 or any(carriers.values()):
        raise Refused(f'{bundle}: piano-a830-needs-scanout=1 must be once in {exe.name} and nowhere else')


def perfctr_line(kc_data, direct_data):
    """The optional performance-counter method (never a refusal): what the KC offers and what the userland would ask for."""
    offered = sorted({int(m) for m in PERFCTR_KC.findall(kc_data)})
    asked = sorted({int(m) for m in PERFCTR_CLIENT.findall(direct_data)})
    kc_says = f'offers v{",".join(map(str, offered))}' if offered else 'has no perf-counter method'
    user_says = f'profile client v{",".join(map(str, asked))}' if asked else 'no profile client'
    if asked and not offered:
        verdict = 'the profile gets kIOReturnUnsupported and stays off'
    elif asked and offered and not set(asked) & set(offered):
        verdict = 'versions differ: the profile reports unsupported and stays off'
    elif asked:
        verdict = 'the profile can program counters'
    else:
        verdict = 'nothing calls the method'
    return f'perfctr: KC {kc_says}, userland {user_says}: {verdict} (optional, not a refusal)'


def bundle_files(bundle):
    macos = Path(bundle) / 'Contents/MacOS'
    if not macos.is_dir():
        macos = Path(bundle)     # the files alone, copied flat from a tablet
    return macos / 'libvulkan_freedreno.dylib', macos / 'NativeAdrenoMetal'


def trust_hashes(path):
    data = read(path)
    try:
        count, = struct.unpack_from('<I', data)
        hashes = set()
        for offset in struct.unpack_from(f'<{count}I', data, 4):
            version, = struct.unpack_from('<I', data, offset)
            if version != 2:
                raise ValueError(f'version {version} trust module')
            entries, = struct.unpack_from('<I', data, offset + 20)
            hashes.update(data[offset + 24 + 24 * k:offset + 44 + 24 * k] for k in range(entries))
        return hashes
    except (struct.error, ValueError) as error:
        raise Unreadable(f'{path}: not a version-2 trust cache: {error}') from error


def check_bundle_name(kc_version, bundle):
    expected = PLUGIN_NAME.name_for(kc_version) + '.bundle'
    if Path(bundle).name != expected:
        raise Refused(f'A830 PLUGIN NAME MISMATCH: the kernel collection speaks ABI v{kc_version} and names {expected}, '
                      f'but the staged bundle is {Path(bundle).name}; IOGPU would not load it')


MACHO_64 = b'\xcf\xfa\xed\xfe'
FAT_MAGICS = {b'\xca\xfe\xba\xbe': '>', b'\xbe\xba\xfe\xca': '<'}


def thin_cdhash(data):
    """SHA-256 (truncated to 20 bytes) of a thin arm64 Mach-O's SHA-256 CodeDirectory."""
    if data[:4] != MACHO_64:
        return None
    try:
        count, = struct.unpack_from('<I', data, 16)
        at = 32
        for _ in range(count):
            command, size = struct.unpack_from('<II', data, at)
            if size < 8:
                raise ValueError('short Mach-O load command')
            if command == 0x1d:
                offset, length = struct.unpack_from('<II', data, at + 8)
                blob = data[offset:offset + length]
                magic, _, blobs = struct.unpack_from('>III', blob, 0)
                if magic != 0xfade0cc0:
                    raise ValueError('no embedded signature')
                for index in range(blobs):
                    _, start = struct.unpack_from('>II', blob, 12 + 8 * index)
                    cd_magic, cd_length = struct.unpack_from('>II', blob, start)
                    if cd_magic == 0xfade0c02 and blob[start + 37] == 2:
                        return hashlib.sha256(blob[start:start + cd_length]).digest()[:20]
                raise ValueError('no SHA-256 CodeDirectory')
            at += size
    except (IndexError, struct.error) as error:
        raise ValueError(f'malformed Mach-O: {error}') from error
    raise ValueError('Mach-O is not signed')


def macho_hashes(data):
    if data[:4] == MACHO_64:
        return {thin_cdhash(data)}
    endian = FAT_MAGICS.get(data[:4])
    if not endian:
        return set()
    try:
        count, = struct.unpack_from(endian + 'I', data, 4)
        if not count:
            raise ValueError('fat Mach-O has no slices')
        hashes = set()
        for at in range(8, 8 + 20 * count, 20):
            offset, size = struct.unpack_from(endian + 'II', data, at + 8)
            hashes.add(thin_cdhash(data[offset:offset + size]))
        return hashes
    except struct.error as error:
        raise ValueError(f'malformed fat Mach-O: {error}') from error


def check_bundle_trust(bundle, trust_cache):
    """Every thin or fat bundle Mach-O must be signed and wholly trusted; no kit-side helper import."""
    trusted = trust_hashes(trust_cache)
    for path in sorted(Path(bundle).rglob('*')):
        if not path.is_file():
            continue
        try:
            hashes = macho_hashes(path.read_bytes())
        except (OSError, ValueError) as error:
            raise Unreadable(f'{path}: {error}') from error
        for cdhash in sorted(hashes):
            if cdhash not in trusted:
                raise Refused(f'A830 PLUGIN TRUST MISMATCH: {path} CDHash {cdhash.hex()} is absent from {trust_cache}; '
                              'the named bundle would not be trusted on the new kernel')


def run(kc, bundle=None, dylib=None, exe=None, header=None, quiet=False, allow_old_bridge=False, trust_cache=None):
    lines = []
    if bundle:
        kc_v, kc_how = kc_version(kc)
        try:
            kc_v, _, _, _ = PLUGIN_NAME.kc_definition(kc, None if kc_how == 'marker' else kc_v)
        except (OSError, ValueError) as error:
            raise Refused(f'A830 KC PERSONALITY MISMATCH: {error}') from error
        check_bundle_name(kc_v, bundle)
        if trust_cache:
            check_bundle_trust(bundle, trust_cache)
        dylib, exe = bundle_files(bundle)
        direct = exe.with_name('libpiano_a830_direct.dylib')
        if not dylib.exists() and direct.exists():
            version = check_direct(kc, direct, exe, header, lines.append)
            check_scanout(kc, exe, lines.append)
            if not quiet:
                print('\n'.join(lines))
            return version, lines
    version = check(kc, dylib, exe, header, lines.append, allow_old_bridge)
    if exe:
        check_scanout(kc, exe, lines.append)
    if not quiet:
        print('\n'.join(lines))
    return version, lines


def synthetic(directory, kc_marker=None, dylib_imm=3, dylib_marker=None, bridge=None):
    """Tiny stand-in binaries for the self-test: only the patterns this check reads."""
    d = Path(directory)
    kc = d / 'kc.bin'
    kc.write_bytes(b'\0' * 64 + (b'piano-a830-uc-abi=%d\0' % kc_marker if kc_marker else b'') + b'\0' * 64)
    code = struct.pack('<IIII', 0xd503201f, CMP_W8 | (dylib_imm << 10), CCMP_W0_NE, 0xd503201f)
    dylib = d / 'libvulkan_freedreno.dylib'
    dylib.write_bytes(code + b'\0' * 32 + (b'piano-a830-uc-abi=%d\0' % dylib_marker if dylib_marker else b''))
    exe = d / 'NativeAdrenoMetal'
    exe.write_bytes(b'\0' * 16 + (b'_nmb_piano_purgeable_abi_%d\0' % bridge if bridge else b''))
    return kc, dylib, exe


def named_kc_bytes(version, extra=b''):
    """Synthetic KC prelinked info for the embedded self-test, plus its executable marker."""
    import plistlib
    entry = {'CFBundleIdentifier': 'com.unixnu.driver.PianoA830',
             'IOKitPersonalities': {'AGXAccelerator': {
                 'MetalPluginName': PLUGIN_NAME.name_for(version),
                 'MetalPluginClassName': PLUGIN_NAME.CLASS_NAME}}}
    return plistlib.dumps({'_PrelinkInfoDictionary': [entry]}) + f'\0piano-a830-uc-abi={version}\0'.encode() + extra


def self_test(legacy_kc=None, legacy_nam=None):
    failures = 0

    def expect(name, want, fn):
        nonlocal failures
        try:
            fn()
            got = 'PASS'
        except Refused:
            got = 'REFUSE'
        except Unreadable:
            got = 'UNREADABLE'
        ok = got == want
        failures += not ok
        print(f'{"ok  " if ok else "FAIL"} {name}: {got} (want {want})')
    with tempfile.TemporaryDirectory() as tmp:
        kc, dylib, exe = synthetic(tmp, kc_marker=3, dylib_imm=3, dylib_marker=3, bridge=3)
        expect('v3 pair, markers both sides, v3 bridge', 'PASS', lambda: check(kc, dylib, exe))
        kc, dylib, exe = synthetic(tmp, kc_marker=3, dylib_imm=2, bridge=None)
        expect('KC marker v3 vs a v2 Turnip (the KG-d1 shape)', 'REFUSE', lambda: check(kc, dylib, exe))
        kc, dylib, exe = synthetic(tmp, kc_marker=None, dylib_imm=2)
        expect('unmarked v2 KC vs a v2 Turnip', 'PASS', lambda: check(kc, dylib, exe))
        kc, dylib, exe = synthetic(tmp, kc_marker=3, dylib_imm=3, bridge=None)
        expect('v3 pair without the optional bridge runtime', 'PASS', lambda: check(kc, dylib, exe))
        expect('v3 pair without the bridge runtime, legacy --allow-old-bridge', 'PASS',
               lambda: check(kc, dylib, exe, allow_old_bridge=True))
        kc, dylib, exe = synthetic(tmp, kc_marker=3, dylib_imm=3, bridge=2)
        expect('v3 pair with a v2-only bridge runtime', 'REFUSE', lambda: check(kc, dylib, exe))
        kc, dylib, exe = synthetic(tmp, kc_marker=3, dylib_imm=3, dylib_marker=2, bridge=3)
        expect('Turnip marker disagrees with its code', 'REFUSE', lambda: check(kc, dylib, exe))
        kc, dylib, exe = synthetic(tmp, kc_marker=2, dylib_imm=3, bridge=3)
        expect('v2 KC vs a v3 Turnip', 'REFUSE', lambda: check(kc, dylib, exe))
        (Path(tmp) / 'libvulkan_freedreno.dylib').write_bytes(b'\0' * 64)
        expect('a dylib with no Query test', 'UNREADABLE', lambda: check(kc, dylib, exe))
        hdr = Path(tmp) / 'h.h'
        hdr.write_text('enum { NativeAdrenoAbiVersion = 3, };\nstatic const char m[] = "piano-a830-uc-abi=2";\n')
        kc, dylib, exe = synthetic(tmp, kc_marker=3, dylib_imm=3, bridge=3)
        expect('header enum and marker differ', 'REFUSE', lambda: check(kc, dylib, exe, hdr))
        d = Path(tmp) / 'NativeAdrenoMetal6.bundle'
        (d / 'Contents/MacOS').mkdir(parents=True)
        (Path(tmp) / 'kc.bin').write_bytes(named_kc_bytes(6))
        (d / 'Contents/MacOS/libpiano_a830_direct.dylib').write_bytes(b'\0' * 16 + b'piano-a830-uc-abi=6\0')
        (d / 'Contents/MacOS/NativeAdrenoMetal').write_bytes(b'\0' * 16 + b'piano-a830-uc-abi=6\0')
        expect('pure Direct bundle v6 vs a v6 KC', 'PASS', lambda: run(Path(tmp) / 'kc.bin', d, quiet=True))
        (Path(tmp) / 'kc.bin').write_bytes(named_kc_bytes(5))
        expect('pure Direct bundle v6 vs a v5 KC (Maps line, SubmitPins)', 'REFUSE', lambda: run(Path(tmp) / 'kc.bin', d, quiet=True))
        (Path(tmp) / 'kc.bin').write_bytes(named_kc_bytes(3))
        expect('pure Direct bundle v6 vs a v3 KC', 'REFUSE', lambda: run(Path(tmp) / 'kc.bin', d, quiet=True))
        (Path(tmp) / 'kc.bin').write_bytes(named_kc_bytes(6))
        for name in ('libpiano_a830_direct.dylib', 'NativeAdrenoMetal'):
            (d / 'Contents/MacOS' / name).write_bytes(b'\0' * 16 + b'piano-a830-uc-abi=5\0')
        expect('pure Direct bundle v5 (SubmitPins) vs a v6 KC', 'REFUSE', lambda: run(Path(tmp) / 'kc.bin', d, quiet=True))
        (d / 'Contents/MacOS/libpiano_a830_direct.dylib').write_bytes(b'\0' * 16 + b'piano-a830-uc-abi=6\0')
        for kc_extra, client, want in ((b'', b'', 'nothing calls the method'),
                                       (b'', b'piano-a830-perfctr-client=1\0', 'stays off'),
                                       (b'piano-a830-perfctr=1\0', b'', 'nothing calls the method'),
                                       (b'piano-a830-perfctr=1\0', b'piano-a830-perfctr-client=1\0', 'can program counters')):
            (Path(tmp) / 'kc.bin').write_bytes(named_kc_bytes(6, kc_extra))
            (d / 'Contents/MacOS/libpiano_a830_direct.dylib').write_bytes(b'\0' * 16 + b'piano-a830-uc-abi=6\0' + client)
            (d / 'Contents/MacOS/NativeAdrenoMetal').write_bytes(b'\0' * 16 + b'piano-a830-uc-abi=6\0')
            name = f'perfctr KC {kc_extra[:-1].decode() or "-"} userland {client[:-1].decode() or "-"}'

            def probe(want=want):
                _, lines = run(Path(tmp) / 'kc.bin', d, quiet=True)
                if not any(line.startswith('perfctr:') and want in line for line in lines):
                    raise Refused('perfctr line missing or wrong')
            expect(name, 'PASS', probe)
        (Path(tmp) / 'kc.bin').write_bytes(named_kc_bytes(6))
        (d / 'Contents/MacOS/libpiano_a830_direct.dylib').write_bytes(b'\0' * 16 + b'piano-a830-uc-abi=6\0')
        (d / 'Contents/MacOS/NativeAdrenoMetal').write_bytes(b'\0' * 16 + b'piano-a830-uc-abi=3\0')
        expect('pure Direct bundle whose plugin marker disagrees', 'REFUSE', lambda: run(Path(tmp) / 'kc.bin', d, quiet=True))
        (d / 'Contents/MacOS/libpiano_a830_direct.dylib').write_bytes(b'\0' * 64)
        expect('pure Direct dylib with no marker', 'UNREADABLE', lambda: run(Path(tmp) / 'kc.bin', d, quiet=True))
    if legacy_kc and legacy_nam:
        kc_v, _ = kc_version(legacy_kc)
        dylib, exe = bundle_files(legacy_nam)
        want = 'PASS' if kc_v in dylib_accepts(dylib)[0] else 'REFUSE'
        expect(f'real pair {legacy_kc} (v{kc_v}) vs {legacy_nam}', want,
               lambda: check(legacy_kc, dylib, exe))
    print('self-test: %s' % ('FAILED (%d)' % failures if failures else 'passed'))
    return 1 if failures else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--kc')
    ap.add_argument('--nam', help='the NativeAdrenoMetal.bundle directory')
    ap.add_argument('--dylib')
    ap.add_argument('--exe')
    ap.add_argument('--header')
    ap.add_argument('--quiet', action='store_true')
    ap.add_argument('--trust-cache', help='refuse when a staged bundle Mach-O CDHash is absent')
    ap.add_argument('--allow-old-bridge', action='store_true')
    ap.add_argument('--built-plugin', metavar='BUNDLE', help='only: this finished bundle carries the scanout marker, in the plugin alone')
    ap.add_argument('--self-test', action='store_true')
    ap.add_argument('--legacy-kc')
    ap.add_argument('--legacy-nam')
    args = ap.parse_args(argv)
    if args.self_test:
        return self_test(args.legacy_kc, args.legacy_nam)
    if args.built_plugin:
        try:
            check_built_plugin(args.built_plugin)
        except (Refused, Unreadable) as error:
            print(f'check-gpu-abi-match: REFUSED: {error}', file=sys.stderr)
            return 1
        return 0
    if not args.kc or not (args.nam or args.dylib):
        ap.error('--kc and one of --nam / --dylib are required')
    try:
        version, _ = run(args.kc, args.nam, args.dylib, args.exe, args.header, args.quiet, args.allow_old_bridge, args.trust_cache)
    except Refused as error:
        print(f'check-gpu-abi-match: REFUSED: {error}', file=sys.stderr)
        return 1
    except Unreadable as error:
        print(f'check-gpu-abi-match: cannot read: {error}', file=sys.stderr)
        return 2
    if not args.quiet:
        print(f'check-gpu-abi-match: PASS, the kernel collection and the Metal userland both speak A830 user-client ABI v{version}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
