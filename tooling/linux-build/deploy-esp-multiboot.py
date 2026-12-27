#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors.
# Origin: Snapdragon8Elite-Hackintosh tooling/linux/deploy-esp-multiboot.py (MIT); piano path names only.
"""Deploy the Pure UniXNU Multi-OS ESP menu: kernel/ADT/trust/seed payloads, firmware and a clean unixnu.toml.

macOS / HyperOS / Linux / Fastboot switch directly in the UniXNU UEFI menu — our UniXNU UEFI FD with the
firmware/patches/unixnu/0003-UniXNULib-piano-boot-flag-menu-actions menu actions — so the tablet boots without a
PC every day. Pure Python, zero third-party dependencies, safe & idempotent:

  1. NEVER deletes or overwrites EFI/Microsoft, EFI/systemd, EFI/ubuntu, EFI/debian or loader/ (every write is
     under EFI/UniXNU/ and refused elsewhere);
  2. backs up an existing EFI/UniXNU/unixnu.toml to unixnu.toml.bak-<timestamp> before writing;
  3. atomic temp-file write + SHA-256 read-back of every copied payload (kernel.macho, kernel.macho.adt,
     kernel.macho.trustcache, scratch-data.img, firmware files);
  4. generates a clean unixnu.toml (version 1, [boot] timeout 5 default macos connect_all, [ui] landscape splash,
     [kits] autoload false) with macos, optional macos-prev (--keep-prev), android (HyperOS), optional linux and
     fastboot (Reboot to Bootloader) entries;
  5. NEVER writes 3-codes, MACs, serials or personal LBAs (the store LBA only via --data-store-lba).

    deploy-esp-multiboot.py --esp-mount /boot/efi --kc KC --adt ADT --trust TRUST --seed SEED [--gpuaddon PATH]
                            [--pogo-fw PATH]
                            [--firmware-dir DIR] [--profile PATH] [--mem-mode auto|adopted|standard]
                            [--data-store-lba N] [--root-part NAME]
                            [--linux-kernel K] [--linux-dtb D] [--linux-root PART] [--logo-bmp BMP]
                            [--keep-prev] [--ram-dir DIR] [--dry-run]
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time

try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib

D = Path(__file__).resolve().parents[2]
ROOT = 'EFI/UniXNU'
PAYLOADS = ROOT + '/Payloads'
PREV = 'Payloads/previous'   # the --keep-prev rollback directory, relative to EFI/UniXNU
TOML = ROOT + '/unixnu.toml'
PROTECTED_DIRS = ('EFI/Microsoft', 'EFI/systemd', 'EFI/ubuntu', 'EFI/debian', 'loader')
DEFAULT_PROFILE = D / 'configs/profiles/piano-120hz-v2.toml'
DEFAULT_FIRMWARE = D / 'out/firmware'
# The payload roles and the file names DarwinBoot loads below EFI/UniXNU (tooling/k273/build-k273-esp.py's layout).
ROLES = (('kc', 'kernel.macho', 0o755), ('adt', 'kernel.macho.adt', 0o644),
         ('trust', 'kernel.macho.trustcache', 0o644), ('seed', 'scratch-data.img', 0o644))
# --ram-dir candidate sources per role, most specific first; verified against build-A-bundled.json's shas.
RAM_CANDIDATES = {
    'kc': ('out/k273/kc-k273-native.bin', 'out/k27/kc-k27-native.bin'),
    'adt': ('out/adt/piano.adt', 'out/adt/piano-k27.adt'),
    'trust': ('out/userland/full-parity/kernel.macho.trustcache', 'out/userland/stage/kernel.macho.trustcache'),
    'seed': ('out/userland/full-parity/scratch-data.img', 'out/userland/stage/scratch-data.img'),
}


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def adt_has_memory_adoption(adt_path):
    """Return True when ADT_PATH is an Apple Device Tree with /chosen/darwinboot-memory-excluded."""
    if adt_path is None:
        return False
    path = Path(adt_path)
    if not path.is_file():
        return False
    try:
        spec = importlib.util.spec_from_file_location('piano_adt_dump', D / 'tooling/adt/adt-dump.py')
        adt_mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(adt_mod)
        (_, children), _ = adt_mod.parse(path.read_bytes())
    except Exception:
        return False
    for props, _ in children:
        named = dict(props)
        if named.get('name', b'').rstrip(b'\0') == b'chosen':
            return 'darwinboot-memory-excluded' in named
    return False


def load_boot_args_module():
    spec = importlib.util.spec_from_file_location('piano_boot_args', D / 'tooling/adt/boot_args.py')
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def adt_boot_args_set(adt_path):
    """Return the split boot-args set name for ADT_PATH ('ram', '<name>', or '' for bare piano-boot-args),
    or False when ADT_PATH is absent or carries no /chosen/piano-boot-args* property."""
    if adt_path is None:
        return False
    path = Path(adt_path)
    if not path.is_file():
        return False
    try:
        ba = load_boot_args_module()
        found = ba.sets(path.read_bytes())
    except (OSError, SystemExit, ValueError):
        return False
    if not found:
        return False
    if 'piano-boot-args-ram' in found:
        return 'ram'
    for name in sorted(found):
        if name.startswith('piano-boot-args-'):
            return name[len('piano-boot-args-'):]
    if 'piano-boot-args' in found:
        return ''
    return False


def boot_args(profile_path, root_part, data_store_lba, mem_mode='standard', split_boot_args=False):
    """The macos entry's boot line: the profile's tokens with root part, memory mode, store binding, and quiet/keep defaults.
    When split_boot_args is not False (a set name or '' for bare /chosen/piano-boot-args), compacts the line via
    tooling/adt/boot_args.py so DarwinBoot's 1023-byte limit never truncates required tail tokens."""
    profile = tomllib.loads(Path(profile_path).read_text())
    drop = ('native-ufs-root-part=', 'data-persist=', 'data-store-lba=', 'piano-mem-mode=')
    if split_boot_args is not False:
        drop = (*drop, 'piano-boot-args=')
    args = [a for a in profile.get('args', []) if not a.startswith(drop)]
    if mem_mode == 'adopted':
        args.append('piano-mem-mode=adopted')
    if '-v' not in args and '-noprogress' not in args:
        args.append('-noprogress')
    if not any(a.startswith(('gop-keep=', 'native-gop-display-keep=')) for a in args):
        args.append('gop-keep=1')
    args.append(f'native-ufs-root-part={root_part}')
    if data_store_lba is not None:
        args += ['data-persist=2', f'data-store-lba={data_store_lba}']
    else:
        args.append('data-persist=0')
    if split_boot_args is not False:
        ba = load_boot_args_module()
        kept, _tail = ba.fit(args, split_boot_args or 'ram', force=True)
        has_trailing_sel = bool(kept and kept[-1].startswith('piano-boot-args='))
        if split_boot_args == '' and has_trailing_sel:
            kept = kept[:-1]
            has_trailing_sel = False
        # Keep piano-input= on the console line when it fits under 1008 B so both new and older ADTs
        # enable physical buttons (power / volume) out of the box.
        input_tok = next((a for a in reversed(args) if a.startswith('piano-input=')), None)
        if input_tok and not any(t.startswith('piano-input=') for t in kept):
            candidate = ([*kept[:-1], input_tok, kept[-1]] if has_trailing_sel else [*kept, input_tok])
            if len(' '.join(candidate).encode('utf-8')) <= 1008:
                kept = candidate
        line = ' '.join(kept)
        if len(line.encode('utf-8')) >= 1024:
            raise SystemExit(f'split boot-args line is {len(line.encode("utf-8"))} bytes; DarwinBoot limit is 1023')
        return line
    return ' '.join(args)


POGO_FW_CANDIDATES = (
    Path('/lib/firmware/nanosic/piano/MCU_Upgrade.bin'),
    Path('/lib/firmware/nanosic/MCU_Upgrade.bin'),
)


def discover_pogo_fw(explicit):
    """Locate magnetic keyboard firmware MCU_Upgrade.bin from --pogo-fw or standard Linux firmware paths."""
    if explicit is not None:
        path = Path(explicit).resolve()
        if not path.is_file():
            raise SystemExit(f'--pogo-fw {explicit}: no such file')
        return path
    for cand in POGO_FW_CANDIDATES:
        if cand.is_file():
            return cand.resolve()
    return None


def adt_gpuaddon_slot(adt_path):
    """Return True/False when ADT_PATH is a valid Apple Device Tree with/without /chosen/memory-map/GpuAddon,
    or None when ADT_PATH is absent or not a parseable ADT."""
    if adt_path is None:
        return None
    path = Path(adt_path)
    if not path.is_file():
        return None
    try:
        spec = importlib.util.spec_from_file_location('piano_adt_dump', D / 'tooling/adt/adt-dump.py')
        adt_mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(adt_mod)
        _, children = adt_mod.parse_tree(path.read_bytes())
    except Exception:
        return None
    for props, grandchildren in children:
        if dict(props).get('name', b'').rstrip(b'\0') != b'chosen':
            continue
        for child_props, _ in grandchildren:
            named = dict(child_props)
            if named.get('name', b'').rstrip(b'\0') == b'memory-map':
                return 'GpuAddon' in named
        return False
    return None


def discover_gpuaddon(explicit, sources, ram_dir=None, adt_slot=None):
    """Locate kernel.macho.gpuaddon from --gpuaddon, next to --adt/--kc, or inside --ram-dir,
    enforcing DarwinBoot's biconditional (/chosen/memory-map/GpuAddon <=> kernel.macho.gpuaddon)."""
    if explicit is not None:
        path = Path(explicit).resolve()
        if not path.is_file():
            raise SystemExit(f'--gpuaddon {explicit}: no such file')
        if adt_slot is False:
            raise SystemExit(f'--gpuaddon {explicit}: {sources.get("adt")} has no /chosen/memory-map GpuAddon slot '
                             '(DarwinBoot refuses an addon without the slot)')
        return path
    if adt_slot is False:
        return None
    candidates = []
    for role in ('adt', 'kc'):
        src = sources.get(role)
        if src is not None:
            candidates.append(Path(src).parent / 'kernel.macho.gpuaddon')
    if ram_dir is not None:
        r = Path(ram_dir).resolve()
        candidates.extend([
            r / 'kernel.macho.gpuaddon',
            r / 'Payloads/kernel.macho.gpuaddon',
            r / 'EFI/UniXNU/Payloads/kernel.macho.gpuaddon',
        ])
    for cand in candidates:
        if cand.is_file():
            return cand.resolve()
    if adt_slot is True:
        raise SystemExit(f'{sources.get("adt")}: ADT has /chosen/memory-map GpuAddon slot, '
                         'but kernel.macho.gpuaddon was not found; pass --gpuaddon')
    return None


def entry_text(entry):
    return '[[entry]]\n' + ''.join(f'{k} = {json.dumps(str(v))}\n' for k, v in entry.items())


def toml_text(entries, logo=False):
    ui = ('[ui]\ntitle = "Xiaomi Pad 8 Pro"\nlayout = "landscape"\nboot_splash = true\nsplash_hold_ms = 0\n'
          + ('logo = true\nlogo_bmp = "logo.bmp"\n' if logo else ''))
    head = ('# Pure UniXNU Multi-OS menu for Xiaomi Pad 8 Pro (tooling/linux-build/deploy-esp-multiboot.py).\n'
            '# macOS (this deploy), HyperOS (android), Linux (when present) and ABL fastboot switch in the UniXNU UEFI menu.\n'
            'version = 1\n[boot]\ntimeout = 5\ndefault = "macos"\nconnect_all = true\n' + ui + '[kits]\nautoload = false\n')
    return head + ''.join(entry_text(e) for e in entries)


def macos_entry(args_line, path='kernel.macho', initrd='scratch-data.img', title='macOS', ident='macos'):
    return {'id': ident, 'title': title, 'type': 'xnu', 'path': path, 'initrd': initrd, 'args': args_line}


def android_entry():
    return {'id': 'android', 'title': 'HyperOS', 'type': 'action', 'action': 'android'}


def fastboot_entry():
    return {'id': 'fastboot', 'title': 'Reboot to Bootloader', 'type': 'action', 'action': 'fastboot'}


def linux_entry(kernel, dtb, root_part, initrd=None):
    args = (f'root=PARTLABEL={root_part} rootfstype=ext4 rw rootwait acpi=off '
            'console=ttynull quiet loglevel=0 vt.global_cursor_default=0 fbcon=map:9 plymouth.enable=0')
    entry = {'id': 'linux', 'title': 'Linux', 'type': 'linux', 'path': kernel, 'dtb': dtb, 'args': args}
    if initrd:
        entry['initrd'] = initrd
    return entry


def windows_entry(path):
    return {'id': 'windows', 'title': 'Windows', 'type': 'efi', 'path': path}


def find_ci_path(base, parts, require_file=False):
    """Case-insensitive traversal below BASE for FAT32 paths; backtracks across case-colliding dirs."""
    cur = Path(base)
    if not parts:
        return cur
    if not cur.is_dir():
        return None
    want = parts[0].lower()
    matches = [child for child in sorted(cur.iterdir(), key=lambda p: p.name.lower())
               if child.name.lower() == want]
    if len(parts) == 1:
        for child in matches:
            if not require_file or child.is_file():
                return child
        return None
    for child in matches:
        if not child.is_dir():
            continue
        hit = find_ci_path(child, parts[1:], require_file=require_file)
        if hit is not None:
            return hit
    return None


def detect_windows(esp):
    """UEFI backslash path when EFI/Microsoft/Boot/bootmgfw.efi exists (case-insensitive) on ESP."""
    hit = find_ci_path(esp, ('EFI', 'Microsoft', 'Boot', 'bootmgfw.efi'), require_file=True)
    if hit is None:
        return None
    rel = hit.relative_to(esp).parts
    return '\\' + '\\'.join(rel)


def esp_path(path, esp, root_dir):
    """PATH as an entry path UniXNULib resolves below EFI/UniXNU, or None when it is not on the ESP."""
    resolved = Path(path).resolve()
    if resolved.is_relative_to(esp):
        return os.path.relpath(resolved, root_dir)
    return None


def detect_linux(esp, root_dir):
    """(kernel, dtb, initrd_or_none) entry paths in priority order across standard ESP Linux directories."""
    search_dirs = (
        root_dir / 'Linux-yz',
        esp / 'Linux-yz',
        esp / 'EFI/linux',
        esp / 'Linux',
    )
    for candidate_dir in search_dirs:
        if not candidate_dir.is_dir():
            continue
        kernel = candidate_dir / 'vmlinuz'
        if not kernel.is_file():
            continue
        dtb = kernel.with_name(kernel.stem + '.dtb')
        if not dtb.is_file():
            candidates = sorted(candidate_dir.glob('*.dtb'))
            dtb = candidates[0] if candidates else None
        if dtb is None or not dtb.is_file():
            continue
        initrd = None
        for name in ('initrd', 'initrd.img'):
            cand = candidate_dir / name
            if cand.is_file():
                initrd = os.path.relpath(cand, root_dir)
                break
        return (os.path.relpath(kernel, root_dir), os.path.relpath(dtb, root_dir), initrd)
    return None


def load_gpt_plan(gpt_device=None, gpt_file=None, partition=None):
    """Read-only call into sibling gpt-layout.py to resolve data_store_lba, root_part, and linux_root."""
    helper = Path(__file__).resolve().with_name('gpt-layout.py')
    spec = importlib.util.spec_from_file_location('piano_gpt_layout', helper)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    src = gpt_device if gpt_device is not None else gpt_file
    gpt = mod.read_gpt(Path(src))
    plan = mod.plan_macos_layout(gpt, partition_name=partition, device_path=gpt_device)
    roles = plan.get('multiboot') or mod.detect_multiboot_partitions(gpt)
    linux_role = roles.get('linux_root')
    return {
        'root_part': plan['partition'],
        'data_store_lba': plan['data_store_lba'],
        'linux_root': linux_role['name'] if linux_role else 'linux_data',
    }


def ram_dir_sources(ram_dir):
    """role -> path discovered from a RAM build's directory: build-A-bundled.json's shas verified against candidates."""
    ram_dir = Path(ram_dir).resolve()
    record = ram_dir / 'build-A-bundled.json'
    if not record.is_file():
        raise SystemExit(f'--ram-dir {ram_dir}: no build-A-bundled.json (tooling/bootimg/build-ram-images.py writes it)')
    report = json.loads(record.read_text())
    images = report.get('images') or {}
    macos = next((info for name, info in images.items() if name.startswith('boot-piano-macos-ram-')), None)
    if macos is None:
        raise SystemExit(f'{record}: no macOS RAM image record (boot-piano-macos-ram-*): build it first')
    found, tried = {}, []
    for role, _name, _mode in ROLES:
        want = macos.get(f'{role}_sha256')
        for rel in RAM_CANDIDATES[role]:
            cand = D / rel
            tried.append(str(cand))
            if not cand.is_file():
                continue
            if want and sha256(cand) != want:
                continue
            found[role] = cand
            break
    missing = [role for role, _n, _m in ROLES if role not in found]
    if missing:
        raise SystemExit(f'--ram-dir {ram_dir}: no candidate matches the record for {", ".join(missing)} '
                         f'(tried: {"; ".join(tried)}); pass --kc/--adt/--trust/--seed explicitly')
    return found


def atomic_write(dest, data, mode):
    """Temp-file write in dest's directory + os.replace: readers never see a half-written file."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(dir=str(dest.parent), prefix=f'.{dest.name}.')
    try:
        with os.fdopen(fd, 'wb') as handle:
            handle.write(data)
            handle.flush()
            os.fchmod(handle.fileno(), mode)
        os.replace(temporary, dest)
    finally:
        Path(temporary).unlink(missing_ok=True)


def copy_verified(src, dest, mode, guard):
    """Atomic copy + SHA-256 read-back; every destination must be under the guarded directory."""
    src = Path(src)
    if not src.is_file():
        raise SystemExit(f'{src}: no such file')
    if not Path(dest).resolve().is_relative_to(guard):
        raise SystemExit(f'{dest}: refused — only {guard} is ever written')
    data = src.read_bytes()
    atomic_write(dest, data, mode)
    if sha256(dest) != hashlib.sha256(data).hexdigest():
        raise SystemExit(f'{dest}: SHA-256 read-back differs after the copy')
    return hashlib.sha256(data).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--esp-mount', type=Path, help='the mounted FAT32 ESP (e.g. /boot/efi); required unless --dry-run')
    p.add_argument('--kc', type=Path, help='the kernel collection (a 27.3 build)')
    p.add_argument('--adt', type=Path, help='its ADT (the same build)')
    p.add_argument('--trust', type=Path, help='its trust cache (the full-parity staged one covers every Mach-O)')
    p.add_argument('--seed', type=Path, help='its Data seed (the full-parity staged one)')
    p.add_argument('--gpuaddon', type=Path, default=None, help='optional kernel.macho.gpuaddon (auto-detected next to --adt/--kc or in --ram-dir)')
    p.add_argument('--ram-dir', type=Path, help='a RAM build directory: discovers the payloads from build-A-bundled.json')
    p.add_argument('--firmware-dir', type=Path, help=f'firmware to carry (default: {DEFAULT_FIRMWARE})')
    p.add_argument('--profile', type=Path, default=DEFAULT_PROFILE, help='the boot-args profile (default: piano-120hz-v2.toml)')
    p.add_argument('--mem-mode', choices=('auto', 'adopted', 'standard'), default='auto',
                   help='memory mode for unixnu.toml: auto detects /chosen/darwinboot-memory-excluded in the ADT (default)')
    p.add_argument('--data-store-lba', type=int, default=None, metavar='N',
                   help='bind the Data store to LBA N (data-persist=2); unset keeps data-persist=0 volatile-safe')
    p.add_argument('--root-part', default=None, metavar='NAME', help='the root image partition (default: macos, or GPT-detected)')
    gpt_src = p.add_mutually_exclusive_group()
    gpt_src.add_argument('--gpt-device', type=Path, help='read-only block device for automatic root-part/linux-root/data-store-lba')
    gpt_src.add_argument('--gpt-file', type=Path, help='read-only GPT dump file for automatic root-part/linux-root/data-store-lba')
    p.add_argument('--linux-kernel', type=Path, help='a Linux kernel on the ESP to add as an entry')
    p.add_argument('--linux-dtb', type=Path, help='its device tree blob')
    p.add_argument('--linux-root', default=None, metavar='PARTLABEL', help='the Linux entry root partition (default: linux_data, or GPT-detected)')
    win_opt = p.add_mutually_exclusive_group()
    win_opt.add_argument('--windows-efi', default=None, metavar='PATH',
                         help='explicit Windows UEFI loader path (e.g. \\EFI\\Microsoft\\Boot\\bootmgfw.efi)')
    win_opt.add_argument('--no-windows', action='store_true', help='omit the Windows entry even if bootmgfw.efi is present')
    p.add_argument('--pogo-fw', type=Path, default=None, help='optional magnetic keyboard firmware MCU_Upgrade.bin (auto-detected under /lib/firmware/nanosic/)')
    p.add_argument('--logo-bmp', type=Path, help='a boot logo BMP (copied to EFI/UniXNU/logo.bmp)')
    p.add_argument('--keep-prev', action='store_true', help='back the current payloads up to Payloads/previous/ + a macos-prev entry')
    p.add_argument('--dry-run', action='store_true', help='print the full plan and the generated unixnu.toml; write nothing')
    a = p.parse_args()

    if not a.profile.is_file():
        raise SystemExit(f'--profile {a.profile}: not a file')

    gpt_info = None
    if a.gpt_device or a.gpt_file:
        gpt_info = load_gpt_plan(gpt_device=a.gpt_device, gpt_file=a.gpt_file, partition=a.root_part)
    root_part = a.root_part if a.root_part is not None else (gpt_info['root_part'] if gpt_info else 'macos')
    if a.data_store_lba is not None:
        data_store_lba = a.data_store_lba
        lba_source = 'explicit'
    elif gpt_info is not None:
        data_store_lba = gpt_info['data_store_lba']
        lba_source = f'auto:gpt ({a.gpt_device or a.gpt_file})'
    else:
        data_store_lba = None
        lba_source = 'none (volatile data-persist=0)'
    linux_root = a.linux_root if a.linux_root is not None else (gpt_info['linux_root'] if gpt_info else 'linux_data')

    sources = {}
    for role, flag in (('kc', a.kc), ('adt', a.adt), ('trust', a.trust), ('seed', a.seed)):
        if flag:
            sources[role] = Path(flag).resolve()
    if a.ram_dir:
        for role, path in ram_dir_sources(a.ram_dir).items():
            sources.setdefault(role, path)

    if a.mem_mode == 'auto':
        resolved_mem_mode = 'adopted' if adt_has_memory_adoption(sources.get('adt')) else 'standard'
    else:
        resolved_mem_mode = a.mem_mode
    split_set = adt_boot_args_set(sources.get('adt'))
    args_line = boot_args(a.profile, root_part, data_store_lba, mem_mode=resolved_mem_mode, split_boot_args=split_set)
    addon_slot = adt_gpuaddon_slot(sources.get('adt'))
    gpuaddon = discover_gpuaddon(a.gpuaddon, sources, ram_dir=a.ram_dir, adt_slot=addon_slot)
    pogo_fw = discover_pogo_fw(a.pogo_fw)

    esp = a.esp_mount.resolve() if a.esp_mount else None
    root_dir = (esp / ROOT) if esp else None
    linux = None
    if a.linux_kernel:
        if not a.linux_kernel.is_file():
            raise SystemExit(f'--linux-kernel {a.linux_kernel}: not a file')
        dtb = a.linux_dtb
        if dtb is None or not dtb.is_file():
            raise SystemExit('--linux-kernel needs a --linux-dtb that exists')
        if esp is None:
            linux = (str(a.linux_kernel), str(dtb), None)   # dry-run without an ESP: print as given
        else:
            kernel = esp_path(a.linux_kernel, esp, root_dir)
            blob = esp_path(dtb, esp, root_dir)
            if kernel is None or blob is None:
                raise SystemExit('--linux-kernel/--linux-dtb must live on the ESP (the menu resolves them below EFI/UniXNU)')
            linux = (kernel, blob, None)
    elif esp is not None and (root_dir.is_dir() or esp.is_dir()):
        linux = detect_linux(esp, root_dir)

    windows = None
    if not a.no_windows:
        if a.windows_efi:
            windows = a.windows_efi
        elif esp is not None and esp.is_dir():
            windows = detect_windows(esp)

    def prev_boot_args(prev_adt_path):
        if not prev_adt_path or not Path(prev_adt_path).is_file():
            return args_line
        prev_mem = ('adopted' if adt_has_memory_adoption(prev_adt_path) else 'standard') if a.mem_mode == 'auto' else resolved_mem_mode
        return boot_args(a.profile, root_part, data_store_lba, mem_mode=prev_mem, split_boot_args=adt_boot_args_set(prev_adt_path))

    def entries_with(prev, prev_args=None):
        rows = [macos_entry(args_line)]
        if prev:
            rows.append(macos_entry(prev_args if prev_args is not None else args_line,
                                    path=f'{PREV}/kernel.macho',
                                    initrd=f'{PREV}/scratch-data.img',
                                    title='macOS (previous)', ident='macos-prev'))
        rows.append(android_entry())
        if linux:
            rows.append(linux_entry(linux[0], linux[1], linux_root, initrd=linux[2]))
        if windows:
            rows.append(windows_entry(windows))
        rows.append(fastboot_entry())
        return rows

    has_logo = bool(a.logo_bmp or (esp is not None and (root_dir / 'logo.bmp').is_file()))

    if a.dry_run:
        prev = bool(a.keep_prev and esp is not None and (root_dir / 'kernel.macho').is_file())
        dry_prev_args = prev_boot_args(root_dir / 'kernel.macho.adt') if prev else None
        missing = [role for role, _n, _m in ROLES if role not in sources]
        detected_ids = [e['id'] for e in entries_with(prev, dry_prev_args)]
        print('== dry run: nothing is written ==')
        print(f'  entries: {", ".join(detected_ids)}')
        print(f'  data-store-lba: {data_store_lba if data_store_lba is not None else "unset"} ({lba_source})')
        print(f'  protected (untouched): {", ".join(PROTECTED_DIRS)}')
        for role, name, _mode in ROLES:
            src = sources.get(role)
            print(f'  {ROOT}/{name} <- {src}' if src else f'  {ROOT}/{name} <- (no source: {", ".join(missing) or "?"})')
        if gpuaddon is not None:
            print(f'  {ROOT}/kernel.macho.gpuaddon <- {gpuaddon}')
        elif esp is not None and (root_dir / 'kernel.macho.gpuaddon').is_file():
            print(f'  {ROOT}/kernel.macho.gpuaddon -> (remove stale addon)')
        if pogo_fw is not None:
            print(f'  {ROOT}/MCU_Upgrade.bin <- {pogo_fw}')
        else:
            print('  note: MCU_Upgrade.bin not found (optional magnetic keyboard firmware; pass --pogo-fw if needed)')
        if a.logo_bmp:
            print(f'  {ROOT}/logo.bmp <- {a.logo_bmp}')
        elif has_logo:
            print(f'  {ROOT}/logo.bmp (existing; logo = true enabled)')
        if a.firmware_dir and a.firmware_dir.is_dir():
            print(f'  {PAYLOADS}/PianoAudio/fs19xx.fsm + {PAYLOADS}/PianoVideo/* <- {a.firmware_dir}')
        if a.keep_prev:
            print(f'  {PAYLOADS}/previous/ <- the current payloads (rollback via macos-prev)'
                  if prev else '  (note: --keep-prev found no current payloads to back up)')
        if esp is not None and (root_dir / 'unixnu.toml').is_file():
            print(f'  {ROOT}/unixnu.toml.bak-<timestamp> <- the current unixnu.toml')
        print('--- unixnu.toml ---')
        print(toml_text(entries_with(prev, dry_prev_args), logo=has_logo), end='')
        return 0

    if esp is None:
        raise SystemExit('--esp-mount is required (or --dry-run)')
    if not esp.is_dir():
        raise SystemExit(f'--esp-mount {esp}: not a directory')
    if not (esp / 'EFI').is_dir():
        raise SystemExit(f'{esp}: no EFI/ — is this the mounted ESP?')
    missing = [role for role, _n, _m in ROLES if role not in sources]
    if missing:
        raise SystemExit(f'no source for {", ".join(missing)}: pass --kc/--adt/--trust/--seed or --ram-dir')
    root_dir.mkdir(parents=True, exist_ok=True)
    guard = root_dir.resolve()

    # --keep-prev first: what is backed up is what the ESP holds NOW, before this run's payloads land.
    backed_prev = False
    if a.keep_prev:
        for role, name, mode in ROLES:
            current = root_dir / name
            if current.is_file():
                copy_verified(current, root_dir / PREV / name, mode, guard)
                backed_prev = True
        current_addon = root_dir / 'kernel.macho.gpuaddon'
        prev_addon = root_dir / PREV / 'kernel.macho.gpuaddon'
        if current_addon.is_file():
            copy_verified(current_addon, prev_addon, 0o644, guard)
        elif prev_addon.is_file():
            prev_addon.unlink()
        if not backed_prev:
            print('note: --keep-prev found no current payloads to back up (fresh ESP)')

    for role, name, mode in ROLES:
        digest = copy_verified(sources[role], root_dir / name, mode, guard)
        print(f'{ROOT}/{name}: {digest[:16]} <- {sources[role]}')

    dest_addon = root_dir / 'kernel.macho.gpuaddon'
    if gpuaddon is not None:
        digest = copy_verified(gpuaddon, dest_addon, 0o644, guard)
        print(f'{ROOT}/kernel.macho.gpuaddon: {digest[:16]} <- {gpuaddon}')
    elif dest_addon.is_file():
        dest_addon.unlink()
        print(f'{ROOT}/kernel.macho.gpuaddon: removed stale addon (current ADT carries none)')

    if pogo_fw is not None:
        digest = copy_verified(pogo_fw, root_dir / 'MCU_Upgrade.bin', 0o644, guard)
        print(f'{ROOT}/MCU_Upgrade.bin: {digest[:16]} <- {pogo_fw}')
    else:
        print('note: MCU_Upgrade.bin not found (optional magnetic keyboard firmware; pass --pogo-fw if needed)')

    if a.firmware_dir:
        firmware = Path(a.firmware_dir)
        if firmware.is_dir():
            amp = firmware / 'PianoAudio/fs19xx.fsm'
            if amp.is_file():
                copy_verified(amp, root_dir / 'Payloads/PianoAudio/fs19xx.fsm', 0o644, guard)
                print(f'{PAYLOADS}/PianoAudio/fs19xx.fsm: carried')
            video = firmware / 'PianoVideo'
            if video.is_dir():
                for path in sorted(video.rglob('*')):
                    if path.is_file():
                        rel = path.relative_to(video).as_posix()
                        copy_verified(path, root_dir / 'Payloads/PianoVideo' / rel, 0o644, guard)
                print(f'{PAYLOADS}/PianoVideo/: carried')
        elif a.firmware_dir != DEFAULT_FIRMWARE:
            raise SystemExit(f'--firmware-dir {firmware}: not a directory')

    if a.logo_bmp:
        if not a.logo_bmp.is_file():
            raise SystemExit(f'--logo-bmp {a.logo_bmp}: not a file')
        copy_verified(a.logo_bmp, root_dir / 'logo.bmp', 0o644, guard)
        print(f'{ROOT}/logo.bmp: carried')

    toml_path = root_dir / 'unixnu.toml'
    if toml_path.is_file():
        stamp = time.strftime('%Y%m%d-%H%M%S', time.gmtime())
        backup = root_dir / f'unixnu.toml.bak-{stamp}'
        shutil.copyfile(toml_path, backup)
        print(f'{ROOT}/{backup.name}: the previous unixnu.toml kept')
    prev_args = prev_boot_args(root_dir / PREV / 'kernel.macho.adt') if backed_prev else None
    text = toml_text(entries_with(backed_prev, prev_args), logo=has_logo)
    atomic_write(toml_path, text.encode(), 0o644)
    if toml_path.read_text() != text:
        raise SystemExit(f'{ROOT}/unixnu.toml: read-back differs after the write')
    print(f'{ROOT}/unixnu.toml: written (macos{" + macos-prev" if backed_prev else ""}'
          f' + android{", linux" if linux else ""}{", windows" if windows else ""} + fastboot; '
          f'the UniXNU UEFI menu switches between them)')
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except OSError as error:
        raise SystemExit(str(error)) from None