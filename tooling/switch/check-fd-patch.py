#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the switcher menu patch and, with --fd, its presence in a built piano firmware volume."""
import argparse
import lzma
import sys
import uuid
from pathlib import Path

R = Path(__file__).resolve().parents[2]
ACTIONS = ('android', 'android-default', 'macos-default', 'ubuntu', 'ubuntu-default')
LZMA_GUID = uuid.UUID('ee4e5898-3914-4259-9d6e-dc7bd79403cf').bytes_le
# DarwinBoot with firmware/patches/darwinboot/0006 prints the plan it probed (tooling/firmware/build-fd.sh's marker). Before it,
# DarwinBoot read /chosen/piano-extra-ram and the piano-extra-ram-stage argument; 0006 deletes both ("legacy pool is ignored,
# never published"), so an FD with it has no `piano-extra-ram` string and one before it has no plan marker.
MEMORY_PLAN_MARKER = b'memory-plan L%u'
# The same plan line as Print (UTF-16) before D1 moved it to DEBUG, and 0006's AsciiStrCmp key literal (code, kept at any
# DEBUG print level). Any of them marks an FD with 0006.
MEMORY_PLAN_MARKERS = (MEMORY_PLAN_MARKER, 'memory-plan L%u'.encode('utf-16le'), b'piano-memory-plan\0')
# PIL_Reserved (0x89E00000, 406 MiB) holds the remote-processor carve-outs — ADSP runs charging during UEFI, modem/cdsp
# images are loaded there by XBL/PIL — and TZ XPU-protects that range from the AP. The design row (rtype 5, attr 0x400,
# UNCACHED_UNBUFFERED_XN, not system memory) must stay: a cacheable carve-out handed to the DXE allocator faults the bus
# before the picker draws (WP2's rewrite parked both ram FDs in the ABL gray). No patch may turn it into SYS_MEM or a
# cacheable attribute; reclaim of PIL holes happens post-EBS per hole, never as an FD row type.
CARVEOUT_ROW = 'PIL_Reserved'
GUARD_ARM_DEBUG = 'DEBUG ((DEBUG_ERROR, "piano-guard: Gunyah watchdog %a, restart reason bootloader\\n",'
GUARD_ARM_FD_MARKER = b'piano-guard: Gunyah watchdog %a, restart reason bootloader\n'


def guard_uses_debug_only(patch):
    """The guard emits its events once, through DEBUG; no UTF-16 ConOut twin may remain."""
    return GUARD_ARM_DEBUG in patch and 'Print (L"piano-guard' not in patch


def carveout_guard(patches_dir):
    """The patches under patches_dir that turn the remote-processor carve-out row into SYS_MEM or a cacheable attribute."""
    offenders = []
    for patch in sorted(patches_dir.rglob('*.patch')):
        for line in patch.read_text(errors='replace').splitlines():
            if line[:1] == '+' and CARVEOUT_ROW in line and ('SYS_MEM' in line or 'WRITE_BACK' in line):
                offenders.append('%s: %s' % (patch.relative_to(patches_dir), line[1:].strip()))
    return offenders


def piano_firmware_volume(fd):
    """Extract the LZMA guided section in piano.fdf's FVMAIN_COMPACT."""
    guid = fd.find(LZMA_GUID)
    start = guid - 4
    if start < 0 or fd[start + 3] != 2 or guid + 20 > len(fd):
        raise ValueError('missing guided LZMA section')
    size = int.from_bytes(fd[start:start + 3], 'little')
    offset = int.from_bytes(fd[guid + 16:guid + 18], 'little')
    if not 24 <= offset < size <= len(fd) - start:
        raise ValueError('invalid guided LZMA section bounds')
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE, memlimit=64 << 20)
    volume = decoder.decompress(fd[start + offset:start + size], max_length=32 << 20)
    if not decoder.eof:
        raise ValueError('truncated or oversized firmware volume')
    return volume


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fd', type=Path)
    parser.add_argument('--require-efi-map', action='store_true',
                        help='require the EFI-map audit marker, and the probed memory plan (a DarwinBoot with darwinboot 0006) or, '
                             'before 0006, the extra-RAM handoff')
    picker = parser.add_mutually_exclusive_group()
    picker.add_argument('--require-picker', action='store_true', help='require the picker with neutral sprites')
    picker.add_argument('--private-picker', '--require-private-sprites', action='store_true',
                        help='verify all five local v4 sprites in the FD')
    parser.add_argument('--icon-dir', type=Path, help='private v4 icon masters')
    args = parser.parse_args()
    if args.require_efi_map and args.fd is None:
        parser.error('--require-efi-map requires --fd')
    if (args.require_picker or args.private_picker) and args.fd is None:
        parser.error('picker checks require --fd')
    patch = (R / 'firmware/patches/unixnu/0003-UniXNULib-piano-boot-flag-menu-actions.patch').read_text()
    want = (R / 'firmware/selector/bootflag.h').read_text()
    sec = patch.split('b/package/UniXNUPkg/Library/UniXNULib/PianoBootFlag.h', 1)[1].split('\n', 1)[1]
    body = ''.join(line[1:] + '\n' for line in sec.split('\n') if line.startswith('+'))
    checks = [(body == want, 'PianoBootFlag.h in the patch = firmware/selector/bootflag.h'),
              (all(f'"{action}"' in patch for action in ACTIONS), 'the five actions parsed'),
              ('PianoBootFlagAction (PIANO_REQ_ONCE_ANDROID_VALUE)' in patch, 'android = once-Android request'),
              ('PianoBootFlagAction (PIANO_REQ_ONCE_UBUNTU_VALUE)' in patch and
               'PIANO_REQ_ONCE_UBUNTU_VALUE    7' in patch and
               'PIANO_REQ_DEFAULT_UBUNTU_VALUE 8' in patch, 'ubuntu = once/default-Ubuntu requests 7/8'),
              ('PianoBootFlag.c' in patch and 'UniXNULib.inf' in patch, 'sources listed in the inf'),
              ('PianoBootFlagRead (' in patch and 'OUT UINT8  *Val' in patch,
               'the observer boot-flag reader (decision-record freshness) declared')]
    picker_patch = (R / 'firmware/patches/unixnu/0004-UniXNULib-graphical-picker.patch').read_text()
    pogo_patch = (R / 'firmware/patches/unixnu/0005-UniXNULib-include-pogo-keyboard-core.patch').read_text()
    sm8750_patch = (R / 'firmware/patches/unixnu/0006-UniXNULib-include-sm8750-pogo-backend.patch').read_text()
    pogo_wire_patch = (R / 'firmware/patches/unixnu/0007-UniXNULib-wire-sm8750-pogo-platform.patch').read_text()
    tools_patch = (R / 'firmware/patches/unixnu/0010-UniXNULib-piano-tools-suite.patch').read_text()
    splash_patch = (R / 'firmware/patches/mu-silicium/0002-minimal-ring-boot-splash.patch').read_text()
    fb_banner_patch = (R / 'firmware/patches/0003-pianoPkg-silent-fastboot-banner.patch').read_text()
    fb_yield_patch = (R / 'firmware/patches/0005-pianoPkg-fastboot-usb-yield.patch').read_text()
    inf_patches = picker_patch + pogo_patch + sm8750_patch + pogo_wire_patch + tools_patch
    setup = (R / 'tooling/firmware/setup-mu.sh').read_text()
    sources = ('apple_picker.c', 'apple_picker.h', 'picker_font.h', 'picker_sprites.h',
               'uefi_picker_disk_detect.c', 'uefi_picker_disk_detect.h',
               'uefi_picker_glue.c', 'uefi_picker_glue.h', 'pogo_uefi_kb.c', 'pogo_uefi_kb.h',
               'pogo_sm8750_backend.c', 'pogo_sm8750_backend.h',
               'pogo_uefi_platform.c', 'pogo_uefi_platform.h',
               'piano_tools_logic.c', 'piano_tools_logic.h',
               'uefi_picker_record.c', 'uefi_picker_record.h')
    checks.extend([
        (all(f'+  PianoPicker/{src}\n' in inf_patches and src in setup and
             (R / 'firmware/bootmenu' / src).is_file() for src in sources),
         'picker, disk probe, Pogo and Tools sources staged and listed in UniXNULib.inf'),
        ('+    Picker = UniXNUPickerMenuRun' in picker_patch and
         '+  Status = uefi_picker_run (' in picker_patch and
         '+  Status = uefi_picker_run_with_sm8750 (' in pogo_wire_patch,
         'picker and SM8750 Pogo platform wired into the UniXNU entry loop'),
        ('+  Status = PianoToolsRegister ();' in tools_patch and
         'Status = PianoToolsUnregister ();' in tools_patch and
         'PIANO_FASTBOOT_YIELD_PROTOCOL' in fb_yield_patch and 'FbQuiescePogo ()' in fb_yield_patch,
         'built-in UEFI Tools Suite and PianoFastboot USB yield wired'),
        ('+    Preferred = uefi_picker_preferred_from_record (' in tools_patch and
         '+    FlagRead  = (PianoBootFlagRead (&LiveFlag) == EFI_SUCCESS);' in tools_patch and
         '+#include "PianoPicker/uefi_picker_record.h"' in tools_patch,
         'picker preference wired to the selector decision record (uefi_picker_record)'),
        ('+DrawMinimalBootRing (' in splash_patch and
         '-  Status = DisplayBootGraphic (BG_SYSTEM_LOGO);' in splash_patch and
         '+  DEBUG ((DEBUG_INFO, "fastboot: ready as piano-uefi\\n"));' in fb_banner_patch,
         'minimalist ring splash replaces Silicium logo and top-left fastboot text'),
    ])

    # Pre-XNU boot guard (docs/boot-guard.md, lead review 2026-12-08): the FD arms the
    # Gunyah SMCCC watchdog at DeviceBootManager entry with the ABL restart reason set to
    # bootloader, pings only at progress points, and disarms on every non-XNU handoff.
    guard_piano_patch = (R / 'firmware/patches/0009-pianoPkg-pre-xnu-gunyah-guard.patch').read_text()
    guard_unixnu_patch = (R / 'firmware/patches/unixnu/0013-UniXNULib-gunyah-guard-ping-and-non-xnu-disarm.patch').read_text()
    guard_darwinboot_patch = (R / 'firmware/patches/darwinboot/0007-DarwinBoot-gunyah-guard-stage-pings-and-args-gated-disarm.patch').read_text()
    gh_wdt = (R / 'firmware/bootmenu/piano_gh_wdt.h').read_text()
    glue = (R / 'firmware/bootmenu/uefi_picker_glue.c').read_text()
    sec = guard_darwinboot_patch.split('+++ b/DarwinBootPkg/Driver/piano_gh_wdt.h', 1)[1].split('\n', 1)[1]
    body = ''.join(line[1:] + '\n' for line in sec.split('\n') if line.startswith('+'))
    arm_line = guard_piano_patch.find('+  Guarded = PianoGhWdtArm ();')
    after_console = guard_piano_patch.find('DeviceBootManagerAfterConsole')
    poll_guard = guard_piano_patch.find('if (mSuspended || mTransitioning || mBooting || !mPollEnabled)')
    poll_ping = guard_piano_patch.find('+  PianoGhWdtPing ();')
    menu_ping = guard_unixnu_patch.find('+    PianoGhWdtPing ();')
    boot_disarm = guard_unixnu_patch.find('+  PianoGhWdtDisarm ();')
    boot_image = guard_unixnu_patch.find('Status       = gBS->StartImage')
    previous_read = guard_piano_patch.find('PianoGhWdtReadPrevious')
    previous_debug = guard_piano_patch.find('DEBUG ((DEBUG_ERROR, "piano-guard: previous boot: stage 0x%02x site 0x%02x reason 0x%02x guard 0x%02x')
    previous_clear = guard_piano_patch.find('PianoGhWdtClearStage')
    first_stage = guard_piano_patch.find('PianoGhWdtStage (0x01);')
    downstream_patches = guard_unixnu_patch + guard_darwinboot_patch
    downstream_codes = ('10', '11', '12', '13', '21', '22', '23', '24', '25', '26', '27', '30')
    checks.extend([
        (body == gh_wdt, 'the Gunyah guard header in the DarwinBoot patch = firmware/bootmenu/piano_gh_wdt.h'),
        ('GH_WDT_CONTROL  0x86000005ULL' in gh_wdt and 'GH_WDT_SET_TIME 0x86000008ULL' in gh_wdt and
         'GH_WDT_BARK_MS  30000u' in gh_wdt and 'GH_WDT_BITE_MS  32000u' in gh_wdt,
         'the watchdog ids and the 30 s bark / 32 s bite are copied from k27 0056, no new numbers'),
        (arm_line > after_console and arm_line < guard_piano_patch.find('Create SD Card Init Event'),
         'the guard arms at DeviceBootManager entry, before the boot sequence runs'),
        (guard_uses_debug_only(guard_piano_patch) and
         'PIANO_FD_GUARD_TEST_HANG' in guard_piano_patch and 'CpuDeadLoop ();' in guard_piano_patch,
         'one DEBUG-only log line per guard event; the test-only CpuDeadLoop stays behind a build define'),
        (poll_guard >= 0 and poll_ping > poll_guard,
         'the fastboot poll loop pings only when the poll actually runs'),
        (guard_piano_patch.count('PianoGhWdtDisarm ();') == 3 and
         guard_piano_patch.count('PianoGhWdtArm ();') == 4,
         'pianoPkg disarms at every EFI-app handoff and re-arms when the image returns'),
        (guard_unixnu_patch.count('PianoGhWdtDisarm ();') == 1 and
         guard_unixnu_patch.count('PianoGhWdtArm ();') == 1 and
         boot_disarm >= 0 and boot_disarm < boot_image,
         'the picker disarms before every non-XNU StartImage (Linux/Windows/EFI app/tool)'),
        (menu_ping >= 0 and menu_ping < guard_unixnu_patch.find('Status = gBS->WaitForEvent'),
         'the menu tick loop pings at its tick, not from a timer callback of the guard'),
        ('#include "piano_gh_wdt.h"' in glue and 'PianoGhWdtPing();' in glue and
         'piano_gh_wdt.h' in setup and 'piano_gh_wdt.h' in guard_piano_patch,
         'the graphical picker tick pings; the header is staged into both trees and included'),
        (guard_darwinboot_patch.count('+  PianoGhWdtPing ();') >= 7 and
         '+  if (!PianoGhWdtXnuTakesOver (CommandLine)) {' in guard_darwinboot_patch and
         '+    PianoGhWdtDisarm ();' in guard_darwinboot_patch and
         'piano-boot-guard' in guard_darwinboot_patch and 'piano-reset-after' in guard_darwinboot_patch,
         'DarwinBoot pings at the stage boundaries and disarms before the XNU jump only without a guard arg'),
        (not any(tok in guard_piano_patch + guard_unixnu_patch + guard_darwinboot_patch + gh_wdt + glue
                 for tok in ('EVT_TIMER', 'SetTimer (')),
         'no periodic timer-event ping: the guard adds no timer of its own'),
        (downstream_patches.count('PianoGhWdtStage (0x') == 12 and
         all(downstream_patches.count(f'PianoGhWdtStage (0x{code});') == 1 for code in downstream_codes) and
         all(f'PianoGhWdtPing ();   // stage:' in guard_darwinboot_patch and
             f'(VOID)PianoGhWdtStage (0x{code});' in guard_darwinboot_patch
             for code in downstream_codes[4:11]) and
         guard_unixnu_patch.find('PianoGhWdtStage (0x10);') > guard_unixnu_patch.find('gST->FirmwareRevision') >= 0 and
         guard_unixnu_patch.find('PianoGhWdtStage (0x11);') > guard_unixnu_patch.find('config: loaded') >= 0 and
         guard_unixnu_patch.find('PianoGhWdtStage (0x12);') > guard_unixnu_patch.find('Entry = GuardedEntry;') >= 0 and
         guard_unixnu_patch.find('PianoGhWdtStage (0x13);') < guard_unixnu_patch.find('Loader->Boot') and
         guard_darwinboot_patch.find('PianoGhWdtStage (0x30);') > guard_darwinboot_patch.find('ExitBootServices (mImage, Key)'),
         'every one-shot progress point of the list stamps the stage byte (12 stamps)'),
        (after_console < previous_read < previous_debug < previous_clear < first_stage < arm_line,
         'the previous-boot line is read and logged before the arm and before the first stamp'),
    ])
    offenders = carveout_guard(R / 'firmware/patches')
    checks.append((not offenders, 'no patch turns the PIL_Reserved remote-processor carve-out into SYS_MEM or cacheable'
                   + (' (%s)' % '; '.join(offenders) if offenders else '')))
    if args.fd:
        try:
            volume = piano_firmware_volume(args.fd.read_bytes())
        except (OSError, ValueError, lzma.LZMAError) as exc:
            sys.exit(f'FAIL FD extraction: {exc}')
        checks.extend((f'action: {action}\0'.encode() in volume, f'built FD contains menu dispatch for {action}')
                      for action in ACTIONS)
        checks.extend([(b'config: volume %s' in volume, 'built FD contains RAM payload precedence'),
                       ('taken (largest run)'.encode('utf-16le') in volume, 'built FD contains the extended DarwinBoot window'),
                       (GUARD_ARM_FD_MARKER in volume, 'built FD contains the guard arm line (DEBUG, no ConOut)')])
        if args.require_picker or args.private_picker:
            flavor, other = ('private', 'neutral') if args.private_picker else ('neutral', 'private')
            checks.append((f'picker: {flavor} sprites\0'.encode() in volume and
                           f'picker: {other} sprites\0'.encode() not in volume,
                           f'built FD contains the picker with {flavor} sprites'))
            sys.path.insert(0, str(R / 'tooling/bootmenu'))
            from picker_assets import verify_volume
            try:
                record = verify_volume(volume, allow_neutral=args.require_picker, icon_dir=args.icon_dir)
                for name, digest in record['sprite_sha256'].items():
                    checks.append((True, f"{record['sprites']} {name} sprite sha256 {digest}"))
            except (OSError, ValueError) as error:
                checks.append((False, str(error)))
            checks.append((b'picker: detected OS mask 0x%x\0' in volume,
                           'built FD contains picker boot target detection'))
            checks.append((b'pogo: %a (%a)\0' in volume and b'fastboot: handoff cancelled, Pogo quiesce failed\n\0' in volume,
                           'built FD contains SM8750 Pogo platform wiring'))
            checks.append((b'tools: registered %u built-in piano tool(s)\0' in volume,
                           'built FD contains built-in UEFI Tools Suite'))
            checks.append((b'fastboot: USB suspend %r\n\0' in volume and b'fastboot: USB resume %r\n\0' in volume,
                           'built FD contains PianoFastboot USB yield protocol'))
        if args.require_efi_map:
            probed = any(marker in volume for marker in MEMORY_PLAN_MARKERS)
            checks.append((probed or b'piano-extra-ram\0' in volume,
                           'built FD contains the probed memory plan (darwinboot 0006)' if probed
                           else 'built FD contains the extra-RAM handoff'))
            checks.append((b'piano-efi-map-audit\0' in volume, 'built FD contains the EFI-map audit handoff'))
    for ok, message in checks:
        print(('PASS ' if ok else 'FAIL ') + message)
    failures = sum(not ok for ok, _ in checks)
    print(f'{"FAIL" if failures else "PASS"}: FD patch checks, {failures} failures')
    return int(bool(failures))


if __name__ == '__main__':
    sys.exit(main())
