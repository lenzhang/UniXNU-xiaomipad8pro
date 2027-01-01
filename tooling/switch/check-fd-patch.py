#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the switcher menu patch and, with --fd, its presence in a built piano firmware volume."""
import argparse
import lzma
import re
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

# --require-loader, the FD of a kit that ships the loader boot_a with its logo (2026-12-17, defects 1-3 before macOS draws):
# no debug text reaches the panel, and the boot logo readers are compiled in. Print (L"...") goes to ConOut, the panel, as
# UTF-16; DEBUG ((...)) goes to the firmware's log (its buffer and the serial console) as ASCII.
UTF16 = lambda text: text.encode('utf-16le')
BOOT_LOGO_ESP_PATH = '\\EFI\\UniXNU\\boot-logo.bin'
# mu-silicium 0003: the firmware reads the ESP before its first boot picture (SimpleFbDxe installs this protocol until then).
BOOT_PICTURE_PENDING_GUID = uuid.UUID('214F699C-A7DF-480F-971C-B9C21F146559').bytes_le
LOADER_VOLUME_MARKERS = (
    (MEMORY_PLAN_MARKER, 'the probed memory plan logs through DEBUG (D1, darwinboot 0006)'),
    (b'piano-guard: previous boot', 'the Gunyah guard logs through DEBUG (pianoPkg 0009)'),
    (b'DARWINBOOT: boot logo esp=', 'DarwinBoot reads the boot logo from the targeted ESP (darwinboot 0011)'),
    (BOOT_PICTURE_PENDING_GUID, 'the firmware reads the ESP before its first boot picture (mu-silicium 0003)'),
)
# Text of the installed line's FD that reached the panel on every boot (BOOT-FINAL.md defects 2 and 3, 2026-12-18).
LOADER_VOLUME_REFUSED = (
    (UTF16('memory-plan L%u'), 'memory-plan line on the panel (Print, before D1)'),
    (UTF16('piano-guard'), 'guard event on the panel (Print)'),
    (UTF16('hand-off L%u'), 'hand-off dump on the panel (Print)'),
)
# Every UTF-16 (ConOut) line of DarwinBoot a loader FD may hold: its failure paths, and the one degraded path (the window
# shrunk to the largest run). Anything else is debug text on the panel.
DARWINBOOT_PANEL_LINES = frozenset((
    'DARWINBOOT: %s attr %lx size %lu limit %lu',
    'DARWINBOOT: __PRELINK_INFO rejected (%d: %a); refusing boot',
    'DARWINBOOT: boot args rejected at %lu',
    'DARWINBOOT: boot refused: %r; firmware retained',
    'DARWINBOOT: ramdisk layout rejected, %lu bytes',
    'DARWINBOOT: unsupported inputs or exception level; firmware retained',
    'DARWINBOOT: used %lu window %lu kernel %lu ramdisk %lu',
    'DARWINBOOT: window 0x%lx requested, 0x%lx taken (largest run) at 0x%lx',
))

# The text list of UniXNULib and its Tools page (W-527): the start menu is the only menu of this firmware.
OLD_MENU = ('UniXNUMenuRunTools (&', 'UniXNUMenuRun (', 'PianoToolsRegister', 'PianoTools.c')
OLD_MENU_TEXT = ('tools: registered %u built-in piano tool(s)', 'Booting %s in %u s', 'Select an entry', 'Recovery & Bootloop Guard')


def darwinboot_panel_lines(volume):
    """The UTF-16 (ConOut) lines of DarwinBoot a firmware volume holds, each up to its newline."""
    lines = set()
    for found in re.finditer(re.escape(UTF16('DARWINBOOT:')), volume):
        lines.add(volume[found.start():found.start() + 2 * 200].decode('utf-16le', errors='replace').split('\n')[0])
    return lines


def loader_volume_checks(volume):
    """[(ok, message)] of a built firmware volume that a kit ships as the loader's: the readers and the DEBUG-only log lines
    are in, and no debug text goes to the panel."""
    checks = [(marker in volume, ('built FD: ' if marker in volume else 'built FD lacks: ') + what)
              for marker, what in LOADER_VOLUME_MARKERS]
    # One copy of the path per reader (the firmware's and DarwinBoot's: separate modules).
    checks.append((volume.count(UTF16(BOOT_LOGO_ESP_PATH)) >= 2,
                   'built FD: both readers name ' + BOOT_LOGO_ESP_PATH + ' (mu-silicium 0003, darwinboot 0011)'))
    checks += [(marker not in volume, 'built FD has no ' + what) for marker, what in LOADER_VOLUME_REFUSED]
    extra = sorted(darwinboot_panel_lines(volume) - DARWINBOOT_PANEL_LINES)
    checks.append((not extra, 'built FD holds no DarwinBoot panel line outside its failure paths'
                  + ('' if not extra else ': ' + '; '.join(repr(line) for line in extra))))
    return checks


def guard_uses_debug_only(patch):
    """The guard emits its events once, through DEBUG; no UTF-16 ConOut twin may remain."""
    return GUARD_ARM_DEBUG in patch and 'Print (L"piano-guard' not in patch


# These two sites set the restart reason to bootloader themselves: fastboot is where they mean to go.
FASTBOOT_SITES = {'PF_GUARD_FASTBOOT', 'PF_TOOLS_FASTBOOT'}
LEAVES = re.compile(r'PianoFwHaltSite \((PF_\w+)\);|PianoGhWdt(Disarm|Arm) ?\(\);|'
                    r'\bgRT->(ResetSystem) ?\(|\bgBS->(StartImage) ?\(|\b(EfiBootManagerBoot) ?\(')


def leaves_with_guard(text):
    """The restarts, power-offs and started programs of a source text that keep the pre-XNU guard armed. Its restart reason
    is bootloader, so ABL stops in fastboot (W-431, 2026-12-31: choosing HyperOS in the start menu did)."""
    text = re.sub(r'//[^\n]*|/\*.*?\*/', lambda m: '\n' * m[0].count('\n'), text, flags=re.S)
    words = [(m.start(), next(g for g in m.groups() if g)) for m in LEAVES.finditer(text)]
    bad = []
    for i, (at, word) in enumerate(words):
        if word in ('ResetSystem', 'StartImage', 'EfiBootManagerBoot'):
            before, after = words[i - 1][1] if i else '', words[i + 1][1] if i + 1 < len(words) else ''
            if before not in FASTBOOT_SITES and (before, after) != ('Disarm', 'Arm'):
                bad.append('%s at line %d' % (word, text.count('\n', 0, at) + 1))
    return bad


def restarts_into_fastboot(patches, sources, sites):
    """The same from the patches alone: every site of halt_site.h (`sites`) that is not meant for fastboot, and `sources`."""
    known = set(re.findall(r'\bPF_\w+', sites.split('enum piano_fw_site {', 1)[1].split('}', 1)[0]))
    good = set()
    for text in patches:
        after = '\n'.join(line[1:] for line in text.splitlines() if line[:1] in ' +' and line[:3] != '+++')
        for m in re.finditer(r'PianoFwHaltSite \((PF_\w+)\);.*?PianoFwHaltSite \(0\);', after, re.S):
            if 'ResetSystem' in m[0] and not leaves_with_guard(m[0]):
                good.add(m[1])
    bad = sorted(known - FASTBOOT_SITES - {'PF_SELECTOR'} - good)   # the selector runs before the guard is armed
    return bad + ['%s: %s' % (name, what) for name, text in sources.items() for what in leaves_with_guard(text)]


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
    parser.add_argument('--require-loader', action='store_true',
                        help='require the loader\'s FD: no debug text on the panel (the plan and the guard log through DEBUG, no '
                             'DarwinBoot ConOut line outside failure paths) and both boot logo readers')
    picker = parser.add_mutually_exclusive_group()
    picker.add_argument('--require-picker', action='store_true', help='verify the five bundled v4 logos')
    picker.add_argument('--private-picker', '--require-private-sprites', action='store_true',
                        help='verify all five local v4 sprites in the FD')
    parser.add_argument('--icon-dir', type=Path, help='private v4 icon masters')
    parser.add_argument('--sources', type=Path, action='append', default=[],
                        help='a patched firmware source folder: no restart or started program keeps the guard')
    args = parser.parse_args()
    if args.require_efi_map and args.fd is None:
        parser.error('--require-efi-map requires --fd')
    if args.require_loader and args.fd is None:
        parser.error('--require-loader requires --fd')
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
    picker_patch_added = '\n'.join(line for p in sorted((R / 'firmware/patches/unixnu').glob('*.patch'))
                                   for line in p.read_text().splitlines() if line[:1] == '+')
    keyboard_patch = (R / 'firmware/patches/unixnu/0010-UniXNULib-menu-keyboard-and-fastboot.patch').read_text()
    late_patch = (R / 'firmware/patches/unixnu/0016-UniXNULib-the-picker-prepares-the-keyboard.patch').read_text()
    menu = (R / 'firmware/bootmenu/guard/PianoMenu.inc').read_text()
    report_patch = (R / 'firmware/patches/unixnu/0017-UniXNULib-the-menus-input-result.patch').read_text()
    touch_units = {p.name: p.read_text() for p in sorted((R / 'firmware/bootmenu/touch').glob('*')) if p.suffix in ('.cpp', '.c', '.h')}
    fields_patch = (R / 'firmware/patches/unixnu/0019-UniXNULib-the-first-bad-report-and-the-cover.patch').read_text()
    adt = (R / 'firmware/memory/PianoMemoryAdt.inc').read_text()
    result_patch = (R / 'firmware/patches/darwinboot/0017-DarwinBoot-the-menus-input-result.patch').read_text()
    splash_patch = (R / 'firmware/patches/mu-silicium/0002-minimal-ring-boot-splash.patch').read_text()
    fb_banner_patch = (R / 'firmware/patches/0003-pianoPkg-silent-fastboot-banner.patch').read_text()
    fb_yield_patch = (R / 'firmware/patches/0005-pianoPkg-fastboot-usb-yield.patch').read_text()
    inf_patches = picker_patch + pogo_patch + sm8750_patch + pogo_wire_patch + keyboard_patch
    setup = (R / 'tooling/firmware/setup-mu.sh').read_text()
    sources = ('apple_picker.c', 'apple_picker.h', 'picker_font.h', 'picker_sprites.h',
               'uefi_picker_disk_detect.c', 'uefi_picker_disk_detect.h',
               'uefi_picker_glue.c', 'uefi_picker_glue.h', 'pogo_uefi_kb.c', 'pogo_uefi_kb.h',
               'pogo_sm8750_backend.c', 'pogo_sm8750_backend.h',
               'pogo_uefi_platform.c', 'pogo_uefi_platform.h',
               'uefi_picker_record.c', 'uefi_picker_record.h')
    checks.extend([
        (all(f'+  PianoPicker/{src}\n' in inf_patches and src in setup and
             (R / 'firmware/bootmenu' / src).is_file() for src in sources),
         'picker, disk probe and Pogo sources staged and listed in UniXNULib.inf'),
        ('+    Index = UniXNUPickerMenuRun (' in picker_patch and
         '  Status = uefi_picker_run_with_sm8750 (' in menu,
         'picker and SM8750 Pogo platform wired into the UniXNU entry loop'),
        (not any(name in text for name in OLD_MENU for text in (menu, picker_patch_added)),
         'the start menu has no way into the text list or its Tools page'),
        ('  if (!BeginPickerPogo (Config->Volume)) {' in menu and '+BeginPickerPogo (' in late_patch and
         'pogo_uefi_session_begin' in late_patch,
         'the picker is drawn before the keyboard controller is prepared'),
        ('+  UniXNUMenuInputPublish (TRUE);\n   Status = Loader->Boot (Loader, &Request);\n+  UniXNUMenuInputPublish (FALSE);' in report_patch and
         'PIANO_MENU_GUID' in report_patch and 'PIANO_MENU_GUID' in result_patch and '+      PianoMenuAdt (' in result_patch and
         'Request.BootArgs' not in report_patch,
         'the menu\'s touch and keyboard result goes to macOS in /chosen/piano-menu, not in the boot line'),
        ('+STATIC CHAR8  mMenuInput[192];' in fields_patch and 'PIANO_MENU_BYTES = 192' in adt,
         'the menu\'s result fits its slot'),
        (touch_units and not any(word in text for text in touch_units.values()
                                 for word in ('kSe2', 'kQup1', 'kSmmu', 'GeniSpi', 'Smmu', 'dc civac')),
         'the menu\'s touch code uses the TLMM only: no serial engine, no DMA, no SMMU (it stopped a tablet)'),
        ('+  Status = UniXNUPogoRegisterQuiesce ();' in keyboard_patch and 'FbQuiescePogo ()' in fb_yield_patch,
         'PianoFastboot stops the menu\'s cover keyboard before it takes USB'),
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
    checks.append((
        '  if (Countdown && (Bound & (1u << PICKER_INSTALL))) {' in menu and
        '    if (uefi_picker_record_wants_maint (' in menu and
        '      return Targets[PICKER_INSTALL];' in menu and
        '+#include "PianoPicker/uefi_picker_record.h"' in keyboard_patch,
        'a consumed once-maintenance request starts maint-linux, on the first pass only'))
    guard_darwinboot_patch = (R / 'firmware/patches/darwinboot/0007-DarwinBoot-gunyah-guard-stage-pings-and-args-gated-disarm.patch').read_text()
    gh_wdt = (R / 'firmware/bootmenu/piano_gh_wdt.h').read_text()
    glue = (R / 'firmware/bootmenu/uefi_picker_glue.c').read_text()
    tick = (R / 'firmware/bootmenu/guard/PianoTick.h').read_text()   # the menus' one wait: ping, then stall
    sec = guard_darwinboot_patch.split('+++ b/DarwinBootPkg/Driver/piano_gh_wdt.h', 1)[1].split('\n', 1)[1]
    body = ''.join(line[1:] + '\n' for line in sec.split('\n') if line.startswith('+'))
    arm_line = guard_piano_patch.find('+  Guarded = PianoGhWdtArm ();')
    after_console = guard_piano_patch.find('DeviceBootManagerAfterConsole')
    poll_guard = guard_piano_patch.find('if (mSuspended || mTransitioning || mBooting || !mPollEnabled)')
    poll_ping = guard_piano_patch.find('+  PianoGhWdtPing ();')
    boot_disarm = guard_unixnu_patch.find('+  PianoGhWdtDisarm ();')
    boot_image = guard_unixnu_patch.find('Status       = gBS->StartImage')
    previous_read = guard_piano_patch.find('PianoGhWdtReadPrevious')
    previous_debug = guard_piano_patch.find('DEBUG ((DEBUG_ERROR, "piano-guard: previous boot: stage 0x%02x site 0x%02x reason 0x%02x guard 0x%02x')
    previous_clear = guard_piano_patch.find('PianoGhWdtClearStage')
    first_stage = guard_piano_patch.find('PianoGhWdtStage (0x01);')
    into_fastboot = restarts_into_fastboot(
        (guard_piano_patch, guard_unixnu_patch),
        {p.name: p.read_text() for p in sorted((R / 'firmware/bootmenu/guard').glob('*.inc'))},
        (R / 'firmware/selector/halt_site.h').read_text())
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
        (len(re.findall(r'PianoGhWdtDisarm \(\);(?:(?!PianoGhWdt).)*?(?:StartImage|EfiBootManagerBoot) \(', guard_piano_patch, re.S)) == 3 and
         guard_piano_patch.count('PianoGhWdtArm ();') == guard_piano_patch.count('PianoGhWdtDisarm ();') + 1,
         'pianoPkg disarms at every EFI-app handoff and re-arms when the image returns'),
        (not into_fastboot,
         'every restart and power-off of the menus disarms the guard first, so ABL does not stop in fastboot: %s'
         % (', '.join(into_fastboot) or 'none left')),
        (0 <= boot_disarm < boot_image,
         'the picker disarms before every non-XNU StartImage (Linux/Windows/EFI app/tool)'),
        ('PianoMenuWait (PIANO_MENU_POLL_US)' in menu and 'WaitForEvent' not in menu and 'Stall' not in menu and
         0 <= tick.find('PianoGhWdtPing();') < tick.find('gBS->Stall('),
         'the menu tick loop pings at its tick, not from a timer callback of the guard'),
        ('#include "piano_gh_wdt.h"' in glue and 'PianoMenuWait(' in glue and 'PianoGhWdtPing();' in tick and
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
    for folder in args.sources:
        # Inject.c starts drivers, which come straight back: that is still the window the guard covers.
        files = [f for f in sorted(folder.rglob('*')) if f.suffix in ('.c', '.inc') and f.name != 'Inject.c']
        left = ['%s: %s' % (f.name, what) for f in files for what in leaves_with_guard(f.read_text(errors='replace'))]
        checks.append((files and not left, 'no restart or started program in the built %s keeps the guard: %s'
                       % (folder.name, ', '.join(left) or 'none left')))
    if args.fd:
        try:
            volume = piano_firmware_volume(args.fd.read_bytes())
        except (OSError, ValueError, lzma.LZMAError) as exc:
            sys.exit(f'FAIL FD extraction: {exc}')
        checks.extend((f'action: {action}\0'.encode() in volume, f'built FD contains menu dispatch for {action}')
                      for action in ACTIONS)
        checks.extend([(b'config: volume %s' in volume, 'built FD contains RAM payload precedence'),
                       (any(marker in volume for marker in MEMORY_PLAN_MARKERS) or UTF16('taken (largest run)') in volume,
                        'built FD contains the live plan or legacy extended window'),
                       (GUARD_ARM_FD_MARKER in volume, 'built FD contains the guard arm line (DEBUG, no ConOut)')])
        if args.require_picker or args.private_picker:
            sys.path.insert(0, str(R / 'tooling/bootmenu'))
            from picker_assets import verify_volume
            try:
                record = verify_volume(volume, policy='private' if args.private_picker else 'bundled', icon_dir=args.icon_dir)
                for name, digest in record['sprite_sha256'].items():
                    checks.append((True, f"{record['sprites']} {name} sprite sha256 {digest}"))
            except (OSError, ValueError) as error:
                checks.append((False, str(error)))
            checks.append((b'picker: detected OS mask 0x%x\0' in volume,
                           'built FD contains picker boot target detection'))
            checks.append((b'pogo: %a (%a)\0' in volume and b'fastboot: handoff cancelled, Pogo quiesce failed\n\0' in volume,
                           'built FD contains SM8750 Pogo platform wiring'))
            left = [text for text in OLD_MENU_TEXT if text.encode() in volume or UTF16(text) in volume]
            checks.append((not left, 'built FD holds no line of the text list or its Tools page'
                           + (': ' + '; '.join(left) if left else '')))
            checks.append((b'fastboot: USB suspend %r\n\0' in volume and b'fastboot: USB resume %r\n\0' in volume,
                           'built FD contains PianoFastboot USB yield protocol'))
        if args.require_efi_map:
            probed = any(marker in volume for marker in MEMORY_PLAN_MARKERS)
            checks.append((probed or b'piano-extra-ram\0' in volume,
                           'built FD contains the probed memory plan (darwinboot 0006)' if probed
                           else 'built FD contains the extra-RAM handoff'))
            checks.append((b'piano-efi-map-audit\0' in volume, 'built FD contains the EFI-map audit handoff'))
        if args.require_loader:
            checks.extend(loader_volume_checks(volume))
    for ok, message in checks:
        print(('PASS ' if ok else 'FAIL ') + message)
    failures = sum(not ok for ok, _ in checks)
    print(f'{"FAIL" if failures else "PASS"}: FD patch checks, {failures} failures')
    return int(bool(failures))


if __name__ == '__main__':
    sys.exit(main())
