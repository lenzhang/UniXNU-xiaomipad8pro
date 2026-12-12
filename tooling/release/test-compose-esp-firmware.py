#!/usr/bin/env python3
"""Host tests for the Step 3.6.23 composer gate: every firmware file the forward collection pins is on the forward ESP."""
import hashlib
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest

COMPOSE = runpy.run_path(str(Path(__file__).with_name('compose-step36p16.py')), run_name='compose_tests')
FIRMWARE = COMPOSE['firmware']
COMMON = COMPOSE['common']
ADDITIONS = COMPOSE['esp_firmware_additions']
ADD = COMPOSE['add_esp_files']
ESP = FIRMWARE.ESP_DIR
PUBLIC = b'public preset bytes\n' * 3
PRIVATE = bytes(range(256)) * 36 + b'\x01' * 12   # 9228 bytes, the size of the owner's mic-ns.bin


def pin(path, data, private=False):
    return FIRMWARE.PIN.pack(FIRMWARE.MAGIC, path.encode(), len(data), 1 if private else 0,
                             hashlib.sha256(data).digest())


def collection(*pins):
    """Stand-in collection bytes: the loader's pins sit in a kext's __const among other bytes."""
    return b'\xcf\xfa\xed\xfe' + b'\0' * 64 + b''.join(p + b'\0' * 13 for p in pins)


@unittest.skipUnless(shutil.which('mformat') and shutil.which('mcopy'), 'mtools')
class EspFirmware(unittest.TestCase):
    def setUp(self):
        self.directory = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.directory)
        self.image = self.directory / 'esp.img'
        with self.image.open('wb') as stream:
            stream.truncate(80 << 20)
        # Some mtools versions add a malformed LFN to a volume label, even on
        # an empty image. These fixtures exercise file entries and free space.
        subprocess.run(['mformat', '-i', self.image, '-F', '-c', '1', '::'], check=True)
        for folder in ('EFI', 'EFI/UniXNU', 'EFI/UniXNU/firmware', 'EFI/UniXNU/firmware/PianoAudio'):
            subprocess.run(['mmd', '-i', self.image, f'::/{folder}'], check=True)
        preset = self.directory / 'fs19xx.fsm'
        preset.write_bytes(PUBLIC)
        subprocess.run(['mcopy', '-i', self.image, preset, f'::/{ESP}/PianoAudio/fs19xx.fsm'], check=True)
        self.staged = self.directory / 'firmware'
        (self.staged / 'PianoAudio').mkdir(parents=True)

    def files(self):
        read = COMMON.fat32_read(self.image)
        self.assertEqual(read['problems'], [])
        return read['files']

    def test_present_pins_need_nothing(self):
        self.assertEqual(ADDITIONS(collection(pin('PianoAudio/fs19xx.fsm', PUBLIC)), self.files(), None), {})

    def test_a_missing_pin_without_firmware_dir_is_refused(self):
        kc = collection(pin('PianoAudio/fs19xx.fsm', PUBLIC), pin('PianoAudio/mic-ns.bin', PRIVATE, private=True))
        with self.assertRaisesRegex(SystemExit, 'lacks: pass --firmware-dir.*private pin'):
            ADDITIONS(kc, self.files(), None)

    def test_a_wrong_staged_copy_is_refused_without_a_hash(self):
        kc = collection(pin('PianoAudio/mic-ns.bin', PRIVATE, private=True))
        (self.staged / 'PianoAudio/mic-ns.bin').write_bytes(PRIVATE[:-1] + b'\x02')
        with self.assertRaises(SystemExit) as caught:
            ADDITIONS(kc, self.files(), self.staged)
        self.assertIn("another SHA-256 than the pin's", str(caught.exception))
        self.assertNotIn(hashlib.sha256(PRIVATE).hexdigest(), str(caught.exception))

    def test_an_esp_file_that_is_not_the_pinned_one_is_refused(self):
        kc = collection(pin('PianoAudio/fs19xx.fsm', PUBLIC + b'x'))
        with self.assertRaisesRegex(SystemExit, 'another file than the collection pins'):
            ADDITIONS(kc, self.files(), self.staged)

    def test_the_missing_pinned_file_is_added_and_reads_back(self):
        kc = collection(pin('PianoAudio/fs19xx.fsm', PUBLIC), pin('PianoAudio/mic-ns.bin', PRIVATE, private=True))
        (self.staged / 'PianoAudio/mic-ns.bin').write_bytes(PRIVATE)
        before = {name: hashlib.sha256(data).hexdigest() for name, data in self.files().items()}
        added = ADDITIONS(kc, self.files(), self.staged)
        self.assertEqual(sorted(added), [f'{ESP}/PianoAudio/mic-ns.bin'])
        ADD(self.image, added)
        after = {name: hashlib.sha256(data).hexdigest() for name, data in self.files().items()}
        self.assertEqual(after, {**before, f'{ESP}/PianoAudio/mic-ns.bin': hashlib.sha256(PRIVATE).hexdigest()})
        self.assertEqual(ADDITIONS(kc, self.files(), None), {})
        read = subprocess.run(['mtype', '-i', self.image, f'::/{ESP}/PianoAudio/mic-ns.bin'], capture_output=True, check=True)
        self.assertEqual(read.stdout, PRIVATE)
        check = subprocess.run(['/sbin/fsck_msdos', '-n', self.image], capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
        self.assertNotIn('MODIFIED', check.stdout + check.stderr)
        self.assertNotIn('Free space', check.stdout + check.stderr)

    def test_installed_calibration_gets_the_matching_executable(self):
        calibration = 'PianoAudio/mic-ns.bin'
        module = 'PianoAudio/fluence-ef.bin'
        ADD(self.image, {f'{ESP}/{calibration}': PRIVATE})
        binary = bytes(range(256)) * 1957
        kc = collection(pin(calibration, PRIVATE, private=True), pin(module, binary, private=True))
        with self.assertRaisesRegex(SystemExit, 'fluence-ef.bin'):
            ADDITIONS(kc, self.files(), None)
        (self.staged / module).write_bytes(binary)
        added = ADDITIONS(kc, self.files(), self.staged)
        self.assertEqual(list(added), [f'{ESP}/{module}'])
        ADD(self.image, added)
        files = self.files()
        self.assertEqual(files[f'{ESP}/{calibration}'], PRIVATE)
        self.assertEqual(files[f'{ESP}/{module}'], binary)
        self.assertEqual(ADDITIONS(kc, files, None), {})
        subprocess.run(['/sbin/fsck_msdos', '-n', self.image], capture_output=True, check=True)

    def test_installed_endfire_elf_survives_the_runtime_pack_upgrade(self):
        calibration = 'PianoAudio/mic-ns.bin'
        old = 'PianoAudio/fluence-ef.bin'
        new = 'PianoAudio/fluence-pd.bin'
        ADD(self.image, {f'{ESP}/{calibration}': PRIVATE, f'{ESP}/{old}': b'old module'})
        before = self.files()
        data = bytes(range(256)) * 10226
        (self.staged / new).write_bytes(data)
        kc = collection(pin(calibration, PRIVATE, private=True), pin(new, data, private=True))
        added = ADDITIONS(kc, before, self.staged)
        self.assertEqual(list(added), [f'{ESP}/{new}'])
        ADD(self.image, added)
        self.assertEqual(self.files(), {**before, f'{ESP}/{new}': data})
        self.assertEqual(ADDITIONS(kc, self.files(), None), {})
        subprocess.run(['/sbin/fsck_msdos', '-n', self.image], check=True, capture_output=True)

    def test_two_missing_private_pins_are_added_together(self):
        # A unit installed on Step 3.6.22 holds neither file of the audio pair: the Step 3.6.24 collection pins
        # both, and one pass adds the two without disturbing the file the ESP already held.
        calibration = 'PianoAudio/mic-ns.bin'
        module = 'PianoAudio/fluence-ef.bin'
        binary = bytes(range(255, -1, -1)) * 1957
        kc = collection(pin(calibration, PRIVATE, private=True), pin(module, binary, private=True))
        (self.staged / calibration).write_bytes(PRIVATE)
        (self.staged / module).write_bytes(binary)
        before = {name: hashlib.sha256(data).hexdigest() for name, data in self.files().items()}
        added = ADDITIONS(kc, self.files(), self.staged)
        self.assertEqual(sorted(added), [f'{ESP}/{module}', f'{ESP}/{calibration}'])
        ADD(self.image, added)
        files = self.files()
        after = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
        self.assertEqual(after, {**before, f'{ESP}/{calibration}': hashlib.sha256(PRIVATE).hexdigest(),
                                 f'{ESP}/{module}': hashlib.sha256(binary).hexdigest()})
        self.assertEqual(ADDITIONS(kc, files, None), {})
        check = subprocess.run(['/sbin/fsck_msdos', '-n', self.image], capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
        self.assertNotIn('MODIFIED', check.stdout + check.stderr)

    def test_a_new_directory_is_made(self):
        data = b'video firmware\n'
        kc = collection(pin('PianoVideo/vpu.mbn', data))
        (self.staged / 'PianoVideo').mkdir()
        (self.staged / 'PianoVideo/vpu.mbn').write_bytes(data)
        added = ADDITIONS(kc, self.files(), self.staged)
        ADD(self.image, added)
        self.assertEqual(self.files()[f'{ESP}/PianoVideo/vpu.mbn'], data)
        check = subprocess.run(['/sbin/fsck_msdos', '-n', self.image], capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stdout + check.stderr)


COMPOSER = Path(__file__).with_name('compose-step36p16.py')


class InstalledPredecessor(unittest.TestCase):
    """The composer's option gate: Step 3.6.25 takes the installed Step 3.6.23 kit (--step23), as Step 3.6.24 does."""

    def compose(self, *argv):
        return subprocess.run([sys.executable, '-B', str(COMPOSER), *argv], capture_output=True, text=True)

    def test_step_25_is_admitted_with_the_installed_step_3_6_23_only(self):
        # Step 3.6.24 was held at NO-GO and never installed: both units are on Step 3.6.23 (installed.json names
        # esp-s36p23-{pad1,pad2}-k5bac90d8.img). There is no --step24: no kit of the held step is ever a predecessor.
        refused = '--step23 is required only for Step 3.6.24 and Step 3.6.25'
        # The five positionals are fixture names: the gate decides before any of them is read.
        for argv, message in (
            (['--step', '25', '--audited-kc-dir', 'k'], refused),
            (['--step', '25', '--audited-kc-dir', 'k', '--step22', 'x'], '--step22 is required only for Step 3.6.23'),
            (['--step', '25', '--audited-kc-dir', 'k', '--step23', 'x', '--step22', 'y'],
             '--step22 is required only for Step 3.6.23'),
            (['--step', '24', '--audited-kc-dir', 'k'], refused),
            (['--step', '25', '--audited-kc-dir', 'k', '--step24', 'x'], 'unrecognized arguments: --step24'),
            (['--step', '25'], '--audited-kc-dir is required only for Steps 3.6.18 through 3.6.25'),
        ):
            with self.subTest(argv=argv):
                result = self.compose(*argv, 'p', 'o', 'l', 'a', 'b')
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_25_passes_the_option_gate_with_step_3_6_23(self):
        # Step 3.6.25 with the Step 3.6.23 kit clears every option check; only the fixture paths stop the composer.
        result = self.compose('--step', '25', '--step23', 'x', '--audited-kc-dir', 'k', 'p', 'o', 'l', 'a', 'b')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn('is required only for', result.stderr)
        self.assertIn('FileNotFoundError', result.stderr)

    def test_the_tables_name_the_installed_step_of_each_release(self):
        self.assertEqual(COMPOSE['INSTALLED_PREDECESSOR'], {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23})
        compose = COMPOSER.read_text()
        self.assertIn('alternate_step = str(INSTALLED_PREDECESSOR[args.step])', compose)
        self.assertIn("f\"esp-{alternate_release}-{pad}-{alternate_pins['tag']}.img\"", compose)
        # The Step 3.6.23 live stage the wrappers verify is the table's entry for both steps that follow it.
        self.assertEqual(COMPOSE['PREDECESSOR_STAGE_SUMS']['23'],
                         '826b6b0a7504fc139b84f33d8fec8a494795b602e2235bd84b92f64ea47d7618')


if __name__ == '__main__':
    unittest.main()
