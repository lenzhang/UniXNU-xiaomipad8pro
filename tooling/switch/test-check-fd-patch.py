#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""check-fd-patch.py --fd on synthetic firmware volumes: no built FD is needed.

The --require-efi-map markers of the two classes of DarwinBoot. Before firmware/patches/darwinboot/0006 it publishes the
extra-RAM handoff (`piano-extra-ram` in the volume); with 0006 that reader is deleted and the FD carries the probed memory
plan (build-fd.sh's marker) instead. The EFI-map audit marker is required of both, and without --require-efi-map neither
handoff is asked for.
"""
import importlib.util
import lzma
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).resolve().parent / 'check-fd-patch.py'
spec = importlib.util.spec_from_file_location('check_fd_patch', TOOL)
check_fd_patch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check_fd_patch)

EXTRA_RAM = b'piano-extra-ram\0'
AUDIT = b'piano-efi-map-audit\0'
# what the plain --fd checks ask of every FD: the five menu actions, the RAM payload precedence and the extended window
PLAIN = b''.join([*(f'action: {action}\0'.encode() for action in check_fd_patch.ACTIONS), b'config: volume %s',
                  'taken (largest run)'.encode('utf-16le'),
                  # the pre-XNU guard's arm line (pianoPkg 0009), asked of every FD as ASCII DEBUG text
                  check_fd_patch.GUARD_ARM_FD_MARKER])
GUARD_ARM_FD_CHECK = 'built FD contains the guard arm line (DEBUG, no ConOut)'
HANDOFF = 'built FD contains the extra-RAM handoff'
PLAN = 'built FD contains the probed memory plan (darwinboot 0006)'
EFI_MAP = 'built FD contains the EFI-map audit handoff'


def image(volume):
    """An FD whose guided LZMA section holds VOLUME, as piano_firmware_volume reads it: the 4 common-section bytes (a 3-byte size
    and type 0x02), the LZMA GUID, DataOffset 24 and the attributes, then the LZMA_ALONE stream."""
    stream = lzma.compress(volume, format=lzma.FORMAT_ALONE)
    size = (24 + len(stream)).to_bytes(3, 'little')
    return b'\x00' * 64 + size + b'\x02' + check_fd_patch.LZMA_GUID + struct.pack('<HH', 24, 1) + stream + b'\xff' * 16


class FdMarkers(unittest.TestCase):
    def run_tool(self, volume, *options):
        with tempfile.TemporaryDirectory(prefix='check-fd-patch-') as scratch:
            fd = Path(scratch) / 'piano.fd'
            fd.write_bytes(image(volume))
            result = subprocess.run([sys.executable, '-I', str(TOOL), '--fd', str(fd), *options], capture_output=True,
                                    text=True, timeout=60)
        return result.returncode, result.stdout

    def test_bundled_picker_checks_the_artwork_and_marker(self):
        sys.path.insert(0, str(check_fd_patch.R / 'tooling/bootmenu'))
        from picker_assets import PUBLIC, sprite_arrays
        tiles = sprite_arrays(PUBLIC.read_text())
        volume = (PLAIN + b'picker: bundled sprites\0picker: detected OS mask 0x%x\0pogo: %a (%a)\0'
                  b'fastboot: handoff cancelled, Pogo quiesce failed\n\0'
                  b'fastboot: USB suspend %r\n\0fastboot: USB resume %r\n\0'
                  + b''.join(part for tile in tiles.values() for part in tile.values()))
        rc, out = self.run_tool(volume, '--require-picker')
        self.assertEqual((rc, out.count('sprite sha256')), (0, 5), out)
        for broken, error in ((volume.replace(tiles['windows']['indices'], b''), 'windows indices'),
                              (volume.replace(b'bundled', b'private'), 'expected bundled'),
                              (volume.replace(b'bundled', b'neutral'), 'neutral picker refused'),
                              (volume + b'tools: registered %u built-in piano tool(s)\0', 'Tools page: tools: registered'),
                              (volume + 'Booting %s in %u s'.encode('utf-16le'), 'Tools page: Booting %s')):
            rc, out = self.run_tool(broken, '--require-picker')
            self.assertEqual(rc, 1, out)
            self.assertIn(error, out)

    def test_the_reader_takes_the_synthetic_volume(self):
        self.assertEqual(check_fd_patch.piano_firmware_volume(image(PLAIN + EXTRA_RAM)), PLAIN + EXTRA_RAM)

    def test_before_0006_the_extra_ram_handoff_is_required(self):
        rc, out = self.run_tool(PLAIN + EXTRA_RAM + AUDIT, '--require-efi-map')
        self.assertEqual((rc, out.count('FAIL ')), (0, 0), out)
        self.assertIn('PASS ' + HANDOFF, out)
        self.assertIn('PASS ' + EFI_MAP, out)
        self.assertNotIn(PLAN, out)

    def test_with_0006_the_probed_plan_replaces_the_handoff(self):
        rc, out = self.run_tool(PLAIN + check_fd_patch.MEMORY_PLAN_MARKER + AUDIT, '--require-efi-map')
        self.assertEqual((rc, out.count('FAIL ')), (0, 0), out)
        self.assertIn('PASS ' + PLAN, out)
        self.assertIn('PASS ' + EFI_MAP, out)
        self.assertNotIn(HANDOFF, out)

    def test_every_0006_plan_marker_counts(self):
        # D1 moved the plan line from Print (UTF-16) to DEBUG (ASCII); the key literal survives a stripped DEBUG level.
        for marker in check_fd_patch.MEMORY_PLAN_MARKERS:
            with self.subTest(marker=marker):
                rc, out = self.run_tool(PLAIN + marker + AUDIT, '--require-efi-map')
                self.assertEqual((rc, out.count('FAIL ')), (0, 0), out)
                self.assertIn('PASS ' + PLAN, out)
                self.assertNotIn(HANDOFF, out)

    def test_no_handoff_of_either_class_fails(self):
        rc, out = self.run_tool(PLAIN + AUDIT, '--require-efi-map')
        self.assertEqual(rc, 1)
        self.assertEqual(out.count('FAIL '), 1)
        self.assertIn('FAIL ' + HANDOFF, out)

    def test_the_audit_marker_is_required_of_both(self):
        for volume in (PLAIN + EXTRA_RAM, PLAIN + check_fd_patch.MEMORY_PLAN_MARKER):
            with self.subTest(volume=len(volume)):
                rc, out = self.run_tool(volume, '--require-efi-map')
                self.assertEqual(rc, 1)
                self.assertEqual(out.count('FAIL '), 1, out)
                self.assertIn('FAIL ' + EFI_MAP, out)

    def test_without_require_efi_map_no_handoff_is_asked_for(self):
        for volume in (PLAIN, PLAIN + EXTRA_RAM, PLAIN + check_fd_patch.MEMORY_PLAN_MARKER):
            with self.subTest(volume=len(volume)):
                rc, out = self.run_tool(volume)
                self.assertEqual((rc, out.count('FAIL ')), (0, 0), out)
                for line in (HANDOFF, PLAN, EFI_MAP):
                    self.assertNotIn(line, out)
    def test_guard_debug_form_passes(self):
        rc, out = self.run_tool(PLAIN)
        self.assertEqual((rc, out.count('FAIL ')), (0, 0), out)
        self.assertIn('PASS ' + GUARD_ARM_FD_CHECK, out)

    def test_legacy_guard_conout_marker_fails(self):
        legacy = PLAIN.replace(check_fd_patch.GUARD_ARM_FD_MARKER,
                               'piano-guard: Gunyah watchdog'.encode('utf-16le') + b'piano-guard: %a\n')
        rc, out = self.run_tool(legacy)
        self.assertEqual(rc, 1)
        self.assertEqual(out.count('FAIL '), 1, out)
        self.assertIn('FAIL ' + GUARD_ARM_FD_CHECK, out)


class GuardPatchLog(unittest.TestCase):
    def test_real_patch_uses_debug_only(self):
        patch = (check_fd_patch.R / 'firmware/patches/0009-pianoPkg-pre-xnu-gunyah-guard.patch').read_text()
        self.assertTrue(check_fd_patch.guard_uses_debug_only(patch))

    def test_leftover_guard_print_fails(self):
        patch = (check_fd_patch.R / 'firmware/patches/0009-pianoPkg-pre-xnu-gunyah-guard.patch').read_text()
        self.assertFalse(check_fd_patch.guard_uses_debug_only(patch + '+  Print (L"piano-guard: leftover\\n");\n'))

    def test_missing_guard_debug_form_fails(self):
        self.assertFalse(check_fd_patch.guard_uses_debug_only('DEBUG ((DEBUG_ERROR, "piano-guard: old\\n"));'))


def utf16(text):
    return text.encode('utf-16le')


# What a loader FD holds (--require-loader): the DEBUG-only plan and guard lines, both logo readers (one copy of the ESP path
# each), and the firmware's pending-picture protocol GUID; and nothing of the installed line's panel text.
LOADER = (PLAIN + check_fd_patch.MEMORY_PLAN_MARKER + b'piano-guard: previous boot: stage 0x%x\n'
          + b'DARWINBOOT: boot logo esp=%p path=\\EFI\\UniXNU\\boot-logo.bin status=%r bytes=%lu\n'
          + check_fd_patch.BOOT_PICTURE_PENDING_GUID + 2 * utf16('\\EFI\\UniXNU\\boot-logo.bin'))


class LoaderFd(unittest.TestCase):
    """--require-loader: no debug text reaches the panel (BOOT-FINAL.md defects 2 and 3, 2026-12-18) and the logo is read."""

    run_tool = FdMarkers.run_tool

    def failures(self, volume):
        rc, out = self.run_tool(volume, '--require-loader')
        return rc, [line for line in out.splitlines() if line.startswith('FAIL')]

    def test_the_loader_volume_passes(self):
        rc, failed = self.failures(LOADER)
        self.assertEqual((rc, failed), (0, []))

    def test_without_the_option_nothing_of_the_loader_is_asked(self):
        rc, out = self.run_tool(PLAIN)
        self.assertEqual(rc, 0, out)
        self.assertNotIn('boot logo', out)

    def test_each_reader_and_debug_only_line_is_required(self):
        for marker, what in check_fd_patch.LOADER_VOLUME_MARKERS:
            with self.subTest(what=what):
                rc, failed = self.failures(LOADER.replace(marker, b'', 1))
                self.assertNotEqual(rc, 0)
                self.assertTrue(any(what in line for line in failed), failed)

    def test_both_logo_readers_name_the_path(self):
        once = LOADER.replace(utf16('\\EFI\\UniXNU\\boot-logo.bin'), b'', 1) + utf16('\\EFI\\UniXNU\\boot-logo.bin')
        rc, failed = self.failures(once.replace(utf16('\\EFI\\UniXNU\\boot-logo.bin'), b'', 1))
        self.assertNotEqual(rc, 0)
        self.assertTrue(any('both readers name' in line for line in failed), failed)

    def test_panel_text_of_the_installed_line_is_refused(self):
        for marker, what in check_fd_patch.LOADER_VOLUME_REFUSED:
            with self.subTest(what=what):
                rc, failed = self.failures(LOADER + marker)
                self.assertNotEqual(rc, 0)
                self.assertTrue(any(what in line for line in failed), failed)

    def test_a_darwinboot_panel_line_outside_the_failure_paths_is_refused(self):
        rc, failed = self.failures(LOADER + utf16('DARWINBOOT: memory-plan bank %u\n'))
        self.assertNotEqual(rc, 0)
        self.assertTrue(any('memory-plan bank' in line for line in failed), failed)

    def test_the_failure_path_lines_may_stay_on_the_panel(self):
        text = b''.join(utf16(line + '\n') for line in sorted(check_fd_patch.DARWINBOOT_PANEL_LINES))
        rc, failed = self.failures(LOADER + text)
        self.assertEqual([line for line in failed if 'DarwinBoot panel line' in line], [], failed)

    def test_the_option_needs_the_volume(self):
        result = subprocess.run([sys.executable, '-I', str(TOOL), '--require-loader'], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 2)
        self.assertIn('--require-loader requires --fd', result.stderr)

    def test_the_installed_lines_volume_is_not_a_loader(self):
        rc, failed = self.failures(PLAIN + check_fd_patch.MEMORY_PLAN_MARKER + utf16('memory-plan L%u') + utf16('piano-guard'))
        self.assertNotEqual(rc, 0)
        self.assertGreaterEqual(len(failed), 4, failed)


class CarveoutRow(unittest.TestCase):
    """The PIL_Reserved guard: no patch under firmware/patches/ may turn the remote-processor carve-out
    (ADSP/modem/cdsp, TZ XPU-protected from the AP during UEFI) into SYS_MEM or a cacheable attribute —
    WP2's rewrite parked both ram FDs in the ABL gray before the picker."""

    def guard(self, body):
        with tempfile.TemporaryDirectory(prefix='carveout-') as scratch:
            d = Path(scratch)
            (d / 'darwinboot').mkdir()
            (d / 'darwinboot' / 'x.patch').write_text(body)
            return check_fd_patch.carveout_guard(d)

    def test_a_boot_services_rewrite_is_caught(self):
        bad = self.guard(
            '-  {"PIL_Reserved", 0x89E00000, 0x19700000, AddMem, 5, 0x400, 0, UNCACHED_UNBUFFERED_XN},\n'
            '+  {"PIL_Reserved", 0x89E00000, 0x19700000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},\n')
        self.assertEqual(bad, ['darwinboot/x.patch: {"PIL_Reserved", 0x89E00000, 0x19700000, '
                               'AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},'])

    def test_the_design_row_is_not_flagged(self):
        self.assertEqual(self.guard(
            '+  {"PIL_Reserved", 0x89E00000, 0x19700000, AddMem, 5, 0x400, 0, UNCACHED_UNBUFFERED_XN},\n'), [])

    def test_the_real_patch_set_keeps_the_row(self):
        self.assertEqual(check_fd_patch.carveout_guard(check_fd_patch.R / 'firmware/patches'), [])


if __name__ == '__main__':
    unittest.main()
