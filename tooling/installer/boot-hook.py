#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/boot-hook.py.
# Changed: the image around the Android kernel is this repository's (tooling/switch/pack-selector.py), and always has one, since the
# selector lives behind it; the board file and the image without Android are left out.
"""boot_a as the installer writes it: the tablet's own Android boot image with the selector and UEFI behind its kernel, sealed with the
Android image's AVB properties and a digest; and the RAM image `fastboot boot` starts."""
import hashlib
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[2]
AVBTOOL = REPO / 'tooling/build/support/avbtool.py'
PAGE = 4096
BOOT_VERSION_PROPS = ('com.android.build.boot.os_version', 'com.android.build.boot.security_patch')
INSTALLER_MARK = b'piano.installer=1'
DEFAULT_AVB = dict(rollback_index=1, props={
    'com.android.build.boot.os_version': '15',
    'com.android.build.boot.security_patch': '2026-01-01',
})

_spec = importlib.util.spec_from_file_location('pack_selector', REPO / 'tooling/switch/pack-selector.py')
pack = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(pack)


def need(condition, message):
    if not condition:
        raise ValueError(message)


def checked(function, *args):
    """pack-selector.py ends its program on an image it does not take; here that is an error of this image."""
    try:
        return function(*args)
    except SystemExit as error:
        raise ValueError(str(error)) from None


def parse_avb_footer(data):
    """The AVB footer of a whole partition image, its payload digest checked; None for an unsealed one."""
    return checked(pack.avb_info, data)


def has_linux(kernel):
    """Whether KERNEL is an Android (Linux) kernel: a boot_a that starts macOS alone has the UEFI there, behind a Linux Image header too."""
    return b'Linux version ' in kernel


def unhook_kernel(kernel):
    """(the Android kernel, the UEFI payload) of a kernel pack-selector.wrap() made; None for one it did not."""
    mark = kernel.find(pack.META_MAGIC)
    if mark < 0:
        return None
    need(kernel.find(pack.META_MAGIC, mark + 1) < 0, 'the boot image holds more than one selector')
    offset, code1, _, image_size, uefi_off, uefi_size, size = struct.unpack_from('<QIIQQQQ', kernel, mark + 16)
    need(64 <= size <= offset <= mark and offset < uefi_off and uefi_off + uefi_size <= len(kernel) and
         kernel[mark + 80:mark + 96] == pack.SEL_TAG, 'the selector\'s metadata in the boot image is damaged')
    android = bytearray(kernel[:size])
    struct.pack_into('<I', android, 4, code1)
    struct.pack_into('<Q', android, 16, image_size)
    return bytes(android), kernel[uefi_off:uefi_off + uefi_size]


def read_android(data):
    """An Android v4 boot image, hooked or not, as pack-selector.read_boot gives it, with its own kernel, and the AVB footer."""
    avb = parse_avb_footer(data)
    boot = checked(pack.read_boot, data[:avb['original_size']] if avb else data)
    unhooked = unhook_kernel(boot['kernel'])
    return dict(boot, kernel=unhooked[0] if unhooked else boot['kernel'], uefi=unhooked and unhooked[1], avb=avb)


def avb_props_any(data):
    """Read AVB properties and rollback_index from DATA's AVBf/AVB0 footer even when the payload digest no longer matches
    (for example after Magisk/KernelSU modified boot_a), or None when DATA has no parseable AVB0 block."""
    f = data[-64:]
    if len(f) != 64 or f[:4] != b'AVBf':
        return None
    _, _, orig, vb_off, vb_size = struct.unpack_from('>IIQQQ', f, 4)
    if not (0 < orig <= vb_off and 256 <= vb_size and vb_off + vb_size <= len(data) - 64):
        return None
    v = data[vb_off:vb_off + vb_size]
    if v[:4] != b'AVB0':
        return None
    fields = struct.unpack_from('>IIQQIQQQQQQQQQQQII', v, 4)
    auth, aux_size, alg, desc_off, desc_size, rollback = fields[2], fields[3], fields[4], fields[13], fields[14], fields[15]
    if 256 + auth + aux_size > vb_size or desc_off + desc_size > aux_size or desc_off % 8 or desc_size % 8:
        return None
    p, end = 256 + auth + desc_off, 256 + auth + desc_off + desc_size
    props = {}
    while p < end:
        if end - p < 16:
            return None
        tag, n = struct.unpack_from('>QQ', v, p)
        p += 16
        if n % 8 or n > end - p:
            return None
        body = v[p:p + n]
        p += n
        if tag == 0 and n >= 16:
            kl, vl = struct.unpack_from('>QQ', body, 0)
            key_end, value_end = 16 + kl, 16 + kl + 1 + vl
            if kl and value_end < n and not body[key_end] and not body[value_end]:
                try:
                    key, value = body[16:key_end].decode(), body[key_end + 1:value_end].decode()
                    if '\0' not in key and '\0' not in value:
                        props[key] = value
                except UnicodeDecodeError:
                    pass
    return dict(original_size=orig, partition_size=len(data), rollback_index=rollback, algorithm=alg, props=props)


def resolve_avb(*sources):
    """Best-effort AVB metadata (BOOT_VERSION_PROPS + rollback_index) harvested from any device boot/init_boot/vendor_boot
    partitions, falling back to DEFAULT_AVB only if no source carries an AVB0 descriptor block."""
    found = []
    for src in sources:
        if not src:
            continue
        raw = Path(src).read_bytes() if isinstance(src, (str, os.PathLike, Path)) else src
        avb = avb_props_any(raw)
        if avb:
            found.append(avb)
    if not found:
        return dict(rollback_index=DEFAULT_AVB['rollback_index'], props=dict(DEFAULT_AVB['props']))
    props = {}
    for avb in found:
        if any(k in avb['props'] for k in BOOT_VERSION_PROPS):
            props = dict(avb['props'])
            break
    if not props:
        props = dict(found[0]['props'])
    for suffix in ('os_version', 'security_patch'):
        boot_key = f'com.android.build.boot.{suffix}'
        if boot_key not in props:
            for avb in found:
                for stem in ('boot', 'init_boot', 'vendor_boot'):
                    val = avb['props'].get(f'com.android.build.{stem}.{suffix}')
                    if val:
                        props[boot_key] = val
                        break
                if boot_key in props:
                    break
        props.setdefault(boot_key, DEFAULT_AVB['props'][boot_key])
    rollback = next((a['rollback_index'] for a in found if any(k in a['props'] for k in BOOT_VERSION_PROPS) and a['rollback_index']),
                    max((a['rollback_index'] for a in found), default=0)) or DEFAULT_AVB['rollback_index']
    return dict(rollback_index=rollback, props=props)


def read_android_permissive(data):
    """Parse an Android v4 boot image even when its AVB footer is missing or fails payload digest (for example after
    Magisk, KernelSU or APatch modified boot_a). Still requires a valid v4 boot header and non-installer image."""
    need(INSTALLER_MARK not in data[:PAGE], 'boot image is the installer environment')
    try:
        avb = parse_avb_footer(data)
    except ValueError:
        avb = avb_props_any(data)
    try:
        boot = checked(pack.read_boot, data[:avb['original_size']] if avb else data)
    except ValueError:
        if not avb:
            raise
        boot = checked(pack.read_boot, data)
    unhooked = unhook_kernel(boot['kernel'])
    return dict(boot, kernel=unhooked[0] if unhooked else boot['kernel'], uefi=unhooked and unhooked[1], avb=avb)


def inspect_hooked_boot(data):
    """The UEFI payload of a hooked boot_a, None when it is not hooked. ValueError when it is not a whole sealed boot image."""
    parsed = read_android(data)
    need(parsed['avb'] is not None, 'the boot image has no AVB footer')
    return parsed['uefi']


def modified_android_boot(data):
    """Whether DATA is an unhooked Android v4 boot image with a Linux kernel whose AVB footer is missing or fails digest
    (for example after Magisk, KernelSU or APatch repacked boot_a)."""
    if data[:8] != b'ANDROID!' or INSTALLER_MARK in data[:PAGE]:
        return False
    try:
        boot = read_android_permissive(data)
    except ValueError:
        return False
    if boot['uefi'] is not None or not has_linux(boot['kernel']):
        return False
    try:
        return parse_avb_footer(data) is None
    except ValueError:
        return True


def compose_payload(android, selector, uefi_image):
    """ANDROID (read_android) with SELECTOR and the UEFI of UEFI_IMAGE, a v4 boot image, behind its kernel."""
    uefi = read_android(uefi_image)
    need(not uefi['ramdisk'], 'the UEFI image carries a ramdisk')
    kernel, _ = checked(pack.wrap, android['kernel'], selector, uefi['kernel'], len(android['ramdisk']))
    return checked(pack.write_boot, android, kernel)


def seal_boot_image(payload, avb, output, capacity=pack.BOOT_PARTITION):
    """PAYLOAD in a file of CAPACITY bytes with a hash footer that has AVB's properties and rollback index. It is not signed: the
    unlocked bootloader checks the digest, and shows the same warning for any key but Xiaomi's (docs/uefi-switch-y12t-rebase.md)."""
    need(len(payload) + (1 << 20) <= capacity, f'the boot image ({len(payload)} bytes) leaves no room for its footer')
    props = avb['props']
    seed = hashlib.sha256(payload).digest() + ''.join(f'{key}\0{props[key]}\0' for key in sorted(props)).encode()
    command = [sys.executable, AVBTOOL, 'add_hash_footer', '--partition_name', 'boot', '--partition_size', str(capacity),
               '--algorithm', 'NONE', '--hash_algorithm', 'sha256', '--salt', hashlib.sha256(seed).hexdigest(),
               '--rollback_index', str(avb['rollback_index'])]
    for key in sorted(props):
        command += ['--prop', f'{key}:{props[key]}']
    output = Path(output)
    fd, staged = tempfile.mkstemp(prefix='.boot-hook.', dir=output.parent)
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(payload)
        done = subprocess.run([*map(str, command), '--image', staged], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        need(done.returncode == 0, 'avbtool: ' + done.stdout.strip())
        os.replace(staged, output)
    finally:
        Path(staged).unlink(missing_ok=True)
    return output


def hook_boot_image(android_path, selector_path, uefi_path, output, live_path=None, avb_sources=(),
                    capacity=pack.BOOT_PARTITION, permissive=False):
    """Write the boot_a image: ANDROID_PATH, the tablet's own Android boot image, with the selector and UEFI, sealed as it was. LIVE_PATH is
    the boot_a the bootloader accepts now: its boot version takes the place of an older backup's, since ABL compares it with the version
    its keys are bound to. When PERMISSIVE is true (rooted/modified Android boot_a), AVB props are recovered from AVB_SOURCES."""
    raw_android = Path(android_path).read_bytes()
    if permissive:
        android = read_android_permissive(raw_android)
        need(has_linux(android['kernel']), 'the Android boot image has no Linux kernel')
        avb = dict(android['avb']) if android['avb'] and all(k in android['avb']['props'] for k in BOOT_VERSION_PROPS) \
            else resolve_avb(raw_android, live_path, *avb_sources)
    else:
        android = read_android(raw_android)
        need(android['avb'] is not None, 'the Android boot image has no AVB footer: its boot version is needed')
        avb = dict(android['avb'])
    if live_path:
        live_raw = Path(live_path).read_bytes()
        try:
            live = parse_avb_footer(live_raw)
        except ValueError:
            live = avb_props_any(live_raw) if permissive else None
        if live:
            avb['props'] = {**avb['props'], **{key: value for key, value in live['props'].items() if key in BOOT_VERSION_PROPS}}
    payload = compose_payload(android, Path(selector_path).read_bytes(), Path(uefi_path).read_bytes())
    return seal_boot_image(payload, avb, output, capacity=capacity)


def uefi_payload(uefi_path):
    """The raw v4 UEFI boot image payload (BootShim + UEFI) of UEFI_PATH without any trailing AVB footer."""
    raw = Path(uefi_path).read_bytes()
    avb = avb_props_any(raw)
    body = raw[:avb['original_size']] if avb else raw
    boot = checked(pack.read_boot, body)
    need(not boot['ramdisk'], 'the UEFI image carries a ramdisk')
    return body[:boot['end']], avb


def seal_standalone_boot(uefi_path, output, avb_sources=(), capacity=pack.BOOT_PARTITION):
    """Build a standalone sealed UEFI boot_a (for non-Android layouts when no Android kernel exists on the tablet)."""
    payload, uefi_avb = uefi_payload(uefi_path)
    sources = list(avb_sources)
    if uefi_avb:
        sources.append(uefi_path)
    return seal_boot_image(payload, resolve_avb(*sources), output, capacity=capacity)


def is_standalone_with(data, uefi_path):
    """Whether DATA is already a sealed standalone UEFI boot_a carrying UEFI_PATH."""
    try:
        avb = parse_avb_footer(data)
        payload, _ = uefi_payload(uefi_path)
    except ValueError:
        return False
    return avb is not None and data[:avb['original_size']] == payload


def is_hooked_with(data, selector_path, uefi_path):
    """Whether hook_boot_image with these inputs would write the contents the hooked boot_a DATA already has."""
    android = read_android(data)
    return android['avb'] is not None and data[:android['avb']['original_size']] == \
        compose_payload(android, Path(selector_path).read_bytes(), Path(uefi_path).read_bytes())


def write_v2_boot(kernel, ramdisk, dtb, cmdline, version, addresses):
    need(len(cmdline) < 512, 'command line exceeds 511-byte Android v2 field')
    ka, ra, tags, da = addresses
    hdr = bytearray(PAGE)
    struct.pack_into('<8s10I', hdr, 0, b'ANDROID!', len(kernel), ka, len(ramdisk), ra, 0, 0, tags, PAGE, 2, version)
    hdr[64:64 + len(cmdline)] = cmdline
    digest = hashlib.sha1()
    for part in (kernel, ramdisk, b'', b'', dtb):
        digest.update(part)
        digest.update(struct.pack('<I', len(part)))
    hdr[576:596] = digest.digest()
    struct.pack_into('<IIQ', hdr, 1644, 1660, len(dtb), da)
    out = bytearray(hdr)
    for part in (kernel, ramdisk, dtb):
        if part:
            out += part + bytes((-len(part)) % PAGE)
    return bytes(out)
