#!/usr/bin/env python3
"""Host tests for the Step 3.6.23 composer gate: every firmware file the forward collection pins is on the forward ESP."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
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


class StartupArchive(unittest.TestCase):
    def test_the_archive_must_keep_its_exact_retirement_list(self):
        verify = COMPOSE['verify_startup_retirements']
        with tempfile.TemporaryDirectory() as directory:
            live = Path(directory)
            staging = live / 'staging'
            staging.mkdir()
            name = 'release-startup-retirements.tsv'
            data = b'system\tcom.example.fixture\t/Library/LaunchDaemons/com.example.fixture.plist\n'
            checksum = hashlib.sha256(data).hexdigest()
            (staging / name).write_bytes(data)
            (staging / 'SHA256SUMS').write_text(f'{checksum}  {name}\n')
            status = {'startup_retirements_sha256': checksum, 'retired_launchd': [{'label': 'com.example.fixture'}]}
            with tarfile.open(live / 'userland-update.tar', 'w') as archive:
                archive.add(staging / name, arcname=f'userland/{name}')
                archive.add(staging / 'SHA256SUMS', arcname='userland/SHA256SUMS')
            verify(live, status)
            with tarfile.open(live / 'userland-update.tar', 'w') as archive:
                archive.add(staging / 'SHA256SUMS', arcname='userland/SHA256SUMS')
            with self.assertRaisesRegex(SystemExit, 'lost the pinned startup retirement list'):
                verify(live, status)
            verify(live, {})  # Historical stage metadata carries no migration.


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
            (['--step', '25'], '--audited-kc-dir is required only for Steps 3.6.18 through 3.6.26'),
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
        self.assertEqual({step: prior for step, prior in COMPOSE['INSTALLED_PREDECESSOR'].items() if step <= 25},
                         {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23})
        compose = COMPOSER.read_text()
        self.assertIn('alternate_step = str(INSTALLED_PREDECESSOR[args.step])', compose)
        self.assertIn("f\"esp-{alternate_release}-{pad}-{alternate_pins['tag']}.img\"", compose)
        # The Step 3.6.23 live stage the wrappers verify is the table's entry for both steps that follow it.
        self.assertEqual(COMPOSE['PREDECESSOR_STAGE_SUMS']['23'],
                         '826b6b0a7504fc139b84f33d8fec8a494795b602e2235bd84b92f64ea47d7618')

    def test_a_unit_that_installed_another_build_of_a_step_uses_its_own_live_stage(self):
        # pad2's installed S36p37 carries the userland pad1 installed as S36p38, not pad1's S36p37: Step 3.6.41 for pad2
        # (--predecessor-step 37) admits pad2's live stage; pad1's S36p38 (--step37) keeps the table's.
        self.assertEqual(COMPOSE['UNIT_PREDECESSOR_STAGE_SUMS'],
                         {('37', 'pad2'): '93ae5567694d0420f0e44d592b2a142d80627653f52f76521e44a2eba04b08f5',
                          ('55', 'pad2'): '4a54ac3027e0d6f2edc5decebacdd3df8c87539a9be041b253b95508c0bcb04b'})
        # pad2's Step 3.6.75 (--predecessor-step 55) admits pad2's own S36p55 live stage; pad1's kits keep the table's.
        self.assertEqual(COMPOSE['PREDECESSOR_STAGE_SUMS']['55'],
                         'ace15bcdd063cba66208ad58b277b0d485cb99ca2feb85927aba1f2e31befd7a')
        self.assertEqual(COMPOSE['PREDECESSOR_STAGE_SUMS']['37'],
                         '646851086eefca24690ef6955a179a0000030abee415ad3a905d7d4508149968')
        compose = COMPOSER.read_text()
        self.assertIn('UNIT_PREDECESSOR_STAGE_SUMS.get((alternate_step, pad), PREDECESSOR_STAGE_SUMS[alternate_step]) for pad in pads', compose)
        self.assertIn("pins['live_predecessors'] = {'15': PREDECESSOR_STAGE_SUMS['15'], alternate_step: unit_sums.pop()}", compose)


class Step26Options(unittest.TestCase):
    """The composer's gate for Step 3.6.26: the installed Step 3.6.25 kit (--step25) and the mTHP boot default."""

    def compose(self, *argv):
        return subprocess.run([sys.executable, '-B', str(COMPOSER), *argv, 'p', 'o', 'l', 'a', 'b'],
                              capture_output=True, text=True)

    def test_refusals(self):
        for argv, message in (
            (['--step', '26', '--audited-kc-dir', 'k'], '--step25 is required only for Step 3.6.26'),
            (['--step', '26', '--audited-kc-dir', 'k', '--step23', 'x'],
             '--step23 is required only for Step 3.6.24 and Step 3.6.25'),
            (['--step', '25', '--audited-kc-dir', 'k', '--step23', 'x', '--step25', 'y'],
             '--step25 is required only for Step 3.6.26'),
            (['--step', '25', '--audited-kc-dir', 'k', '--step23', 'x', '--mthp-mode', '1'],
             '--mthp-mode is for Step 3.6.26 on'),
            (['--step', '26', '--audited-kc-dir', 'k', '--step25', 'x', '--mthp-mode', '2'],
             "argument --mthp-mode: invalid choice: '2'"),
            (['--step', '26'], '--audited-kc-dir is required only for Steps 3.6.18 through 3.6.26'),
            (['--step', '27', '--audited-kc-dir', 'k'], '--step26 is required only for Step 3.6.27'),
            (['--step', '26', '--audited-kc-dir', 'k', '--step25', 'x', '--unit-identity', 'pad1=f'],
             '--unit-identity is for Step 3.6.27 on'),
            (['--step', '27', '--audited-kc-dir', 'k', '--step26', 'x', '--pads', 'pad1', '--selector-v2', 'pad2=s'],
             '--selector-v2 PAD=VALUE with PAD one of --pads'),
            (['--step', '27', '--audited-kc-dir', 'k', '--step26', 'x', '--pads', 'pad3'], '--pads: a comma-separated subset'),
            (['--step', '28', '--audited-kc-dir', 'k', '--step27', 'x', '--pads', 'pad1'],
             '--selector-v2 names the signed boot_a of every unit of --pads'),
            (['--step', '27', '--audited-kc-dir', 'k', '--step26', 'x', '--cpuidle', '0'], '--cpuidle is for Step 3.6.28 on'),
            (['--step', '28', '--audited-kc-dir', 'k', '--step27', 'x', '--pads', 'pad1', '--predecessor-step', '27'],
             '--predecessor-step names an installed step, from Step 3.6.29 on'),
            (['--step', '29', '--audited-kc-dir', 'k', '--step28', 'x', '--pads', 'pad2', '--predecessor-step', '29'],
             '--step29 is required only for Step 3.6.29'),
            (['--step', '29', '--audited-kc-dir', 'k', '--step28', 'x', '--pads', 'pad2', '--predecessor-step', '47'],
             '--predecessor-step names an installed step, from Step 3.6.29 on'),
            (['--step', '29', '--audited-kc-dir', 'k', '--step28', 'x', '--pads', 'pad2', '--predecessor-step', '26'],
             '--step26 is required only for Step 3.6.27'),
            (['--step', '29', '--audited-kc-dir', 'k', '--step26', 'x', '--pads', 'pad2', '--predecessor-step', '26',
              '--selector-v2', 'pad2=s'], 'a unit on a line before Step 3.6.27 runs its inherited selector'),
            (['--step', '92', '--audited-kc-dir', 'k', '--installed-kit', 'x'],
             '--installed-kit needs --installed-stage-sum'),
            (['--step', '92', '--audited-kc-dir', 'k', '--installed-kit', 'x', '--installed-stage-sum', '0000000000000000000000000000000000000000000000000000000000000000', '--step91', 'y'],
             '--installed-kit is a respin over this step'),
            (['--step', '92', '--audited-kc-dir', 'k', '--installed-kit', 'x', '--installed-stage-sum', '0000000000000000000000000000000000000000000000000000000000000000',
              '--predecessor-step', '91'], '--installed-kit is a respin over this step'),
            (['--step', '91', '--audited-kc-dir', 'k', '--installed-kit', 'x', '--installed-stage-sum', '0000000000000000000000000000000000000000000000000000000000000000'],
             '--installed-stage-sum differs from the pinned Step 3.6.91 stage sum 6c49068a'),
            (['--step', '92', '--audited-kc-dir', 'k', '--installed-stage-sum', '0000000000000000000000000000000000000000000000000000000000000000'],
             '--installed-stage-sum goes with --installed-kit'),
            (['--step', '93'], "argument --step: invalid choice: '93'"),
        ):
            with self.subTest(argv=argv):
                result = self.compose(*argv)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)

    def test_step_26_passes_the_option_gate_with_step_3_6_25(self):
        for mode in ([], ['--mthp-mode', '0'], ['--mthp-mode', '1'], ['--mthp-mode', '3']):
            with self.subTest(mode=mode):
                result = self.compose('--step', '26', '--step25', 'x', '--audited-kc-dir', 'k', *mode)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertNotIn('is required only for', result.stderr)
                self.assertIn('FileNotFoundError', result.stderr)

    def test_tables(self):
        self.assertEqual(COMPOSE['INSTALLED_PREDECESSOR'][26], 25)
        self.assertEqual(COMPOSE['PREDECESSOR_STAGE_SUMS']['25'],
                         'b957c7956518affef6cf9649a050aeac4ed377d5ad514f8dbe3c23774fe14c2f')
        # Mode 1 is the default: on pad2 silicon it scored 7,000 Geekbench multi-core against 6,927 for mode 3.
        self.assertEqual((COMPOSE['FORWARD_BOOT_STEP'], COMPOSE['MTHP_DEFAULT'], COMPOSE['MTHP_MODES']),
                         (26, 1, (0, 1, 3)))
        compose = COMPOSER.read_text()
        self.assertIn('args.mthp_mode = MTHP_DEFAULT', compose)
        self.assertIn('25: 25, 26: 26, 27: 27, 28: 28, 29: 29, 30: 30, 31: 31, 32: 32, 33: 33, 34: 33, 35: 35, 36: 36, 37: 36, 38: 36, 39: 36, 40: 36, 41: 36, 42: 36, 43: 43, 44: 44, 45: 44, 46: 44, 47: 47, 48: 48, 49: 49, 50: 49, 51: 49, 52: 49, 53: 49, 54: 54, 55: 54, 56: 56, 57: 54, 58: 56, 59: 54, 60: 54, 61: 54, 62: 54, 63: 54, 64: 54, 65: 65, 66: 65, 67: 65, 68: 65, 69: 65, 70: 65, 71: 65, 72: 65, 73: 65, 74: 65, 75: 65, 76: 65, 77: 65, 78: 78, 79: 78, 80: 78, 81: 78, 82: 78, 83: 78, 84: 78, 85: 78, 86: 78, 87: 78, 88: 78, 89: 78, 90: 78, 91: 78, 92: 78}.get(args.step, 17)', compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][92], COMPOSE['PREDECESSOR_STAGE_SUMS']['91']),
                         (91, '6c49068a2eb26b6712b5f7d3d4f1b23b96f87867b87190e3fefc728b93711904'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][91], COMPOSE['PREDECESSOR_STAGE_SUMS']['90']),
                         (90, '886a86b995cfae87f3f72763029b57fad99ec6d7995da2b3f8ba0d6bcdee817e'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][90], COMPOSE['PREDECESSOR_STAGE_SUMS']['89']),
                         (89, '44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][89], COMPOSE['PREDECESSOR_STAGE_SUMS']['88']),
                         (88, '44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][88], COMPOSE['PREDECESSOR_STAGE_SUMS']['87']),
                         (87, '44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][87], COMPOSE['PREDECESSOR_STAGE_SUMS']['86']),
                         (86, '44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][86], COMPOSE['PREDECESSOR_STAGE_SUMS']['85']),
                         (85, '156f175c0f402f319395103cdff4f54b1aa714107bf49d99b9e84ffa92ab5c4a'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][85], COMPOSE['PREDECESSOR_STAGE_SUMS']['84']),
                         (84, '156f175c0f402f319395103cdff4f54b1aa714107bf49d99b9e84ffa92ab5c4a'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][84], COMPOSE['PREDECESSOR_STAGE_SUMS']['83']),
                         (83, '4253fbb6520bb2f7d6fcd29a24a8ead1abded05abf0bac531a2f633b2598a911'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][83], COMPOSE['PREDECESSOR_STAGE_SUMS']['82']),
                         (82, '0070eba0ddae2f50a7603ce4e5a39ceaeedae51c476c650baafd037a308fe944'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][82], COMPOSE['PREDECESSOR_STAGE_SUMS']['81']),
                         (81, '4fb7c29fc65e0fd8103dee715c6b43f412d96158ec6226b8f6f389819bbaf676'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][81], COMPOSE['PREDECESSOR_STAGE_SUMS']['80']),
                         (80, '3f94213e96a4460f7e9a742f09faa4de022c44803c8a148188471909b6b3724c'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][80], COMPOSE['PREDECESSOR_STAGE_SUMS']['79']),
                         (79, '284c3743130df2b4e1ff9181e871ae419e268cd093b93c037cc964068335ef2e'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][79], COMPOSE['PREDECESSOR_STAGE_SUMS']['78']),
                         (78, '72e43832c7d4f8f8ad8ee7d7c5c436a19b3176979789a29a69ecb953380add79'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][78], COMPOSE['PREDECESSOR_STAGE_SUMS']['77']),
                         (77, '5561c031e26f6680c161eef5f2c39ae9e4dc423ce83b5356454dbe2815f37abe'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][77], COMPOSE['PREDECESSOR_STAGE_SUMS']['76']),
                         (76, 'bc10b094e209320b4ff94b6d0665b3be689849dfdaadf9cb07ee2b568029a1b6'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][76], COMPOSE['PREDECESSOR_STAGE_SUMS']['75']),
                         (75, 'f8b6e4650bba9485f80de51658f70ecbcfbabb59a493ba2473b75cfde8f40b3e'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][75], COMPOSE['PREDECESSOR_STAGE_SUMS']['74']),
                         (74, '4e80d68a9e3cf435225b2f8d3a40ad62c2453f11e6a4e7b1f6001ce5e9be3020'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][74], COMPOSE['PREDECESSOR_STAGE_SUMS']['73']),
                         (73, '1a8966c9ffc8b982524e7cd52ec48adcab2226b08703df1932d48007b19b0b5a'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][73], COMPOSE['PREDECESSOR_STAGE_SUMS']['72']),
                         (72, '88b0d19015dcaf03fa7941779ef3027e4f74cf6481d5d8c067a55580076e840a'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][72], COMPOSE['PREDECESSOR_STAGE_SUMS']['71']),
                         (71, '71d42126490be533932f3ae4d1fd323e286bfaf886a5b2aea50c8c06fd5f13c7'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][71], COMPOSE['PREDECESSOR_STAGE_SUMS']['70']),
                         (70, 'dc963b0a7fff2d2833e9774b69e701f543499ad3c3bd82da625a7e7789bd71ff'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][70], COMPOSE['PREDECESSOR_STAGE_SUMS']['69']),
                         (69, '915c8753a8cb2bcba8f4d891dfe7c4297b638b17c3de37009bce994dac24e19b'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][69], COMPOSE['PREDECESSOR_STAGE_SUMS']['68']),
                         (68, 'f992d8c9327e22d898773d7c66aef06bad33d1e6b7654dd10b403c3a0593d0c1'))
        self.assertIn("pins.pop(name, None)", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][68], COMPOSE['PREDECESSOR_STAGE_SUMS']['67']),
                         (67, '624e5cb130a10969cfa5f91b4f75113b972c8cf87da1bc8a201ddf813459a6a0'))
        self.assertIn("for name in ('kc_26c60_sha256', 'kernel_26c60'):", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][67], COMPOSE['PREDECESSOR_STAGE_SUMS']['66']),
                         (66, 'a51f6420eed04afd3dd1c3b623bd7d35d7a6bb418b26a43118a5a46dbef1ed77'))
        self.assertIn("if 'kc_26c60_sha256' not in new_kernels:", compose)
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][66], COMPOSE['PREDECESSOR_STAGE_SUMS']['65']),
                         (65, '560df46149c296488578e3093e666a98ca5a7096fcd1d90da51f3aea2b5e774f'))
        self.assertEqual((COMPOSE['INSTALLED_PREDECESSOR'][27], COMPOSE['PREDECESSOR_STAGE_SUMS']['26']),
                         (26, '328f636ba411848bdefa3913008dea50442e719fc2a3404f7a1ea6a098c90b58'))
        self.assertEqual((COMPOSE['INSTALLED_ROLLBACK_STEP'], COMPOSE['IDENTITY_STEP']), (27, 27))
        self.assertIn('replaced=sorted(pad_replacements)', compose)
        self.assertIn("qualify-nvram-pathb.sh', '--check'", compose)
        self.assertIn("check-fastrpc-boot-pair.py',", compose)


class AlternateEsp(unittest.TestCase):
    """The installed ESP of the predecessor kit: Path B provisioning left esp-<release>-<pad>-<tag>-pathb.img."""

    def setUp(self):
        self.persist = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.persist)
        self.find = COMPOSE['alternate_esp_path']

    def touch(self, *names):
        for name in names:
            (self.persist / name).write_bytes(b'esp')

    def test_pins_name_the_image(self):
        self.touch('esp-s36p25-pad1-k407eba08.img', 'esp-s36p25-pad1-k407eba08-pathb.img')
        pad = {'new_image': 'esp-s36p25-pad1-k407eba08-pathb.img'}
        self.assertEqual(self.find(self.persist, 's36p25', 'pad1', 'k407eba08', pad).name, pad['new_image'])
        pad = {'new_image': 'esp-s36p25-pad1-k407eba08.img'}
        self.assertEqual(self.find(self.persist, 's36p25', 'pad1', 'k407eba08', pad).name, pad['new_image'])

    def test_the_path_b_image_beside_the_forward_esp_wins(self):
        self.touch('esp-s36p25-pad2-k407eba08.img', 'esp-s36p25-pad2-k407eba08-pathb.img')
        self.assertEqual(self.find(self.persist, 's36p25', 'pad2', 'k407eba08', {}).name,
                         'esp-s36p25-pad2-k407eba08-pathb.img')

    def test_a_kit_without_path_b_keeps_its_forward_esp(self):
        self.touch('esp-s36p23-pad1-k5bac90d8.img')
        self.assertEqual(self.find(self.persist, 's36p23', 'pad1', 'k5bac90d8', {'new': 'x'}).name,
                         'esp-s36p23-pad1-k5bac90d8.img')

    def test_a_missing_image_is_refused(self):
        with self.assertRaisesRegex(SystemExit, 'no installed s36p25 ESP'):
            self.find(self.persist, 's36p25', 'pad1', 'k407eba08', {})
        self.touch('esp-s36p25-pad1-k407eba08.img')
        with self.assertRaisesRegex(SystemExit, 'pathb.img'):
            # A pinned image never falls back to another one.
            self.find(self.persist, 's36p25', 'pad1', 'k407eba08', {'new_image': 'esp-s36p25-pad1-k407eba08-pathb.img'})


BOOT_ARGS = COMPOSE['boot_args']
PATH_B = COMPOSE['nvram_path_b']
LINE = ('debug=0x14e native-ufs-root=1 piano-boot-guard=180 data-persist=2 native-ufs-pool-only=1 '
        'piano-boot-args=macos droidvm-utc=1794497308 piano-dpu-dyn-refresh=1')
DIAG = LINE.replace('piano-boot-args=macos', 'piano-boot-args=macos piano-reset-after=240 piano-reset-to=bootloader')
FASTBOOT = 'debug=0x14e data-persist=0 piano-reset-after=1 piano-reset-to=bootloader piano-gpu=0'


def menu(main=LINE, diag=DIAG, timeout=0, drop=()):
    entries = [('macos-27.3', 'xnu', main), ('macos-27.3-diag', 'xnu', diag), ('maint-linux', 'linux', 'rdinit=/init'),
               ('fastboot', 'xnu', FASTBOOT)]
    text = f'# fixture\nversion = 1\n[boot]\ntimeout = {timeout}\ndefault = "macos-27.3"\n[kits]\nautoload = false\n'
    for name, kind, args in entries:
        if name in drop:
            continue
        text += (f'[[entry]]\nid = "{name}"\ntitle = "{name}"\ntype = "{kind}"\n'
                 f'path = "Payloads/k273/kernel.macho"\nargs = "{args}"\n')
    text += '[[entry]]\nid = "reset"\ntitle = "Restart"\ntype = "action"\naction = "reset"\n'
    return text.encode()


class ForwardMenu(unittest.TestCase):
    """forward_menu: validation_disables=0x800 leads the two macOS lines, [boot] timeout becomes 3; nothing else changes."""

    def test_only_the_two_macos_lines_and_timeout_change(self):
        old = menu()
        new, lines = COMPOSE['forward_menu'](old)
        self.assertEqual(lines, {'macos-27.3': f'validation_disables=0x800 {LINE}',
                                 'macos-27.3-diag': f'validation_disables=0x800 {DIAG}'})
        changed = [(a, b) for a, b in zip(old.decode().split('\n'), new.decode().split('\n')) if a != b]
        self.assertEqual(changed, [('timeout = 0', 'timeout = 3'),
                                   (f'args = "{LINE}"', f'args = "validation_disables=0x800 {LINE}"'),
                                   (f'args = "{DIAG}"', f'args = "validation_disables=0x800 {DIAG}"')])
        self.assertIn(f'args = "{FASTBOOT}"', new.decode())
        parsed = COMMON.toml_loads(new.decode())
        self.assertEqual((parsed['boot']['timeout'], parsed['boot']['default']), (3, 'macos-27.3'))
        # Idempotent: a menu that already has timeout = 3 and leads with the key is left as it is.
        self.assertEqual(COMPOSE['forward_menu'](new), (new, lines))
        self.assertEqual(COMPOSE['forward_menu'](menu(timeout=3))[0], new)

    def test_other_boot_fields_are_kept(self):
        old = menu().replace(b'timeout = 0\n', b'timeout = 0\nconnect_all = true\n')
        new, _ = COMPOSE['forward_menu'](old)
        boot = COMMON.toml_loads(new.decode())['boot']
        self.assertEqual((boot['timeout'], boot['connect_all'], boot['default']), (3, True, 'macos-27.3'))

    def test_refusals(self):
        for data, message in (
            (menu(main=LINE + ' piano-reset-after=60'), 'must not carry piano-reset-after'),
            (menu(main='validation_disables=0x0 ' + LINE), 'another validation_disables'),
            (menu(diag=DIAG.replace(' piano-dpu-dyn-refresh=1', '')), 'lacks piano-dpu-dyn-refresh=1'),
            (menu(main=LINE + ' x' * 440), 'over 1023'),
            (menu(timeout=5), 'timeout = 3'),
            (menu(drop=('macos-27.3-diag',)), 'expected one args line'),
        ):
            with self.subTest(message=message):
                with self.assertRaisesRegex(SystemExit, message):
                    COMPOSE['forward_menu'](data)


def adt(tail=b'piano-rtc=1 piano-vm-mthp64k=1 piano-pon-history=1\0', handoff=None):
    props = [('name', b'chosen\0'), ('nvram-proxy-data', bytes(8192)),
             ('nvram-bank-size', struct.pack('<I', 8192)), ('nvram-bank-count', struct.pack('<I', 1))]
    if tail:
        props.append(('piano-boot-args-macos', tail))
    if handoff:
        props.append((PATH_B.PROP, handoff))
    chosen = [[[name, len(value), value, None] for name, value in props], []]
    return BOOT_ARGS.serialize([[['name', 12, b'device-tree\0', None]], [chosen]])


class ForwardAdt(unittest.TestCase):
    """forward_adt: piano-oryon-prime-pull=1, piano-cpufreq-schedutil=1 and piano-vm-mthp64k=<mode> in the line's ADT
    tail, never repeated."""

    def tail(self, data):
        return BOOT_ARGS.sets(data)['piano-boot-args-macos'].split()

    def test_modes(self):
        line = f'validation_disables=0x800 {LINE}'
        for mode, expected in (
            (3, ['piano-rtc=1', 'piano-vm-mthp64k=3', 'piano-pon-history=1', 'piano-oryon-prime-pull=1',
                 'piano-cpufreq-schedutil=1']),
            (1, ['piano-rtc=1', 'piano-vm-mthp64k=1', 'piano-pon-history=1', 'piano-oryon-prime-pull=1',
                 'piano-cpufreq-schedutil=1']),
            (0, ['piano-rtc=1', 'piano-pon-history=1', 'piano-oryon-prime-pull=1', 'piano-cpufreq-schedutil=1']),
        ):
            with self.subTest(mode=mode):
                new = COMPOSE['forward_adt'](adt(), line, mode)
                self.assertEqual(self.tail(new), expected)
                merged, status = BOOT_ARGS.merged(line, new)
                self.assertEqual(status, 'appended')
                self.assertTrue(merged.startswith('validation_disables=0x800 ') and merged.endswith(' '.join(expected)))
                # Applying it again changes nothing: one token per key.
                self.assertEqual(COMPOSE['forward_adt'](new, line, mode), new)

    def test_duplicates_collapse_and_absent_keys_are_added(self):
        new = COMPOSE['forward_adt'](adt(b'piano-oryon-prime-pull=0 a830-x=1 piano-oryon-prime-pull=0\0'), LINE, 3)
        self.assertEqual(self.tail(new), ['piano-oryon-prime-pull=1', 'a830-x=1', 'piano-cpufreq-schedutil=1',
                                          'piano-vm-mthp64k=3'])
        # A set that turns schedutil off gets it on where the key stood, once.
        new = COMPOSE['forward_adt'](adt(b'piano-cpufreq-schedutil=0 a830-x=1 piano-cpufreq-schedutil\0'), LINE, 1)
        self.assertEqual(self.tail(new), ['piano-cpufreq-schedutil=1', 'a830-x=1', 'piano-oryon-prime-pull=1',
                                          'piano-vm-mthp64k=1'])

    def test_cpuidle(self):
        # Step 3.6.28 --cpuidle 0: piano-cpuidle=1 becomes 0 where it stands, once; no level leaves the set as carried.
        tail = b'piano-cpuidle=1 piano-cpuidle-pd=0 a830-x=1 piano-cpuidle=1\0'
        new = COMPOSE['forward_adt'](adt(tail), LINE, 1, 0)
        self.assertEqual(self.tail(new), ['piano-cpuidle=0', 'piano-cpuidle-pd=0', 'a830-x=1', 'piano-oryon-prime-pull=1',
                                          'piano-cpufreq-schedutil=1', 'piano-vm-mthp64k=1'])
        self.assertIn('piano-cpuidle=1', self.tail(COMPOSE['forward_adt'](adt(tail), LINE, 1)))

    def test_sweep_from_step_36(self):
        # Step 3.6.36: piano-cpufreq-sweep=1 appended once (a carried token is replaced where it stands); before, nothing.
        self.assertEqual((COMPOSE['SWEEP_STEP'], COMPOSE['SWEEP_ARGS']), (36, {'piano-cpufreq-sweep': '1'}))
        new = COMPOSE['forward_adt'](adt(), LINE, 1, 0, COMPOSE['SWEEP_ARGS'])
        self.assertEqual(self.tail(new)[-1], 'piano-cpufreq-sweep=1')
        self.assertEqual(COMPOSE['forward_adt'](new, LINE, 1, 0, COMPOSE['SWEEP_ARGS']), new)
        carried = COMPOSE['forward_adt'](adt(b'piano-cpufreq-sweep=0 a830-x=1\0'), LINE, 1, None, COMPOSE['SWEEP_ARGS'])
        self.assertEqual(self.tail(carried)[:2], ['piano-cpufreq-sweep=1', 'a830-x=1'])
        self.assertNotIn('piano-cpufreq-sweep=1', self.tail(COMPOSE['forward_adt'](adt(), LINE, 1, 0)))
        compose = (Path(__file__).with_name('compose-step36p16.py')).read_text()
        self.assertIn('SWEEP_ARGS if args.step >= SWEEP_STEP else None', compose)

    def test_refusals(self):
        with self.assertRaisesRegex(SystemExit, 'selects no piano-boot-args set'):
            COMPOSE['forward_adt'](adt(), LINE.replace('piano-boot-args=macos', ''), 3)
        with self.assertRaisesRegex(SystemExit, 'selects no piano-boot-args set'):
            COMPOSE['forward_adt'](adt(), LINE.replace('piano-boot-args=macos', 'piano-boot-args=0'), 3)
        with self.assertRaisesRegex(SystemExit, 'no /chosen/piano-boot-args-macos'):
            COMPOSE['forward_adt'](adt(tail=None), LINE, 3)


LBA, PAGES = 90734586, 33554432
IDENTITY = bytes(range(32))


def binding_bytes(magic=PATH_B.MAGIC, lba=LBA):
    return magic + b'\x11' * 16 + b'\x22' * 16 + IDENTITY + struct.pack('<QQII', lba, PAGES, 1, 0)


class PathB(unittest.TestCase):
    """stage_path_b: the ledger's provisioned binding becomes one 120-byte /chosen/piano-nvram-path-b."""

    def setUp(self):
        self.directory = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.directory)
        self.binding = self.directory / 'nvram-binding.bin'
        self.binding.write_bytes(binding_bytes())
        self.seed = {'identity_sha256': IDENTITY.hex(), 'pages': PAGES}
        self.store = {'partition': 'macos_data', 'first_lba': LBA, 'reserve_blocks': 262144}
        self.kc = b'\xcf\xfa\xed\xfe' + PATH_B.KC_MARKER

    def stage(self, data, **change):
        values = {'binding': self.binding, 'seed': self.seed, 'store': self.store,
                  'line': f'validation_disables=0x800 {LINE}', 'kc': self.kc, **change}
        return COMPOSE['stage_path_b'](data, values['binding'], values['seed'], values['store'], values['line'],
                                       values['kc'])

    def test_the_binding_is_staged_once_with_120_bytes(self):
        base = COMPOSE['forward_adt'](adt(), LINE, 3)
        staged, record, handoff = self.stage(base)
        self.assertEqual(len(handoff), 120)
        self.assertEqual(handoff, binding_bytes() + bytes(24))
        self.assertEqual(record['binding_sha256'], hashlib.sha256(binding_bytes()).hexdigest())
        self.assertEqual(record['data_first_lba'], LBA)
        self.assertFalse(record['requires_self_contained_data'])
        self.assertEqual(COMPOSE['installed_handoff'](staged), handoff)
        self.assertIsNone(COMPOSE['installed_handoff'](base))
        self.assertEqual(len(staged) - len(base), 36 + 120)
        # Re-staging the same binding over a Path B ADT leaves one property, byte for byte the same ADT.
        self.assertEqual(self.stage(staged)[0], staged)
        # The boot-args set survives the handoff.
        self.assertIn('piano-oryon-prime-pull=1', BOOT_ARGS.sets(staged)['piano-boot-args-macos'].split())

    def test_refusals(self):
        base = adt()
        self.binding.write_bytes(binding_bytes(magic=b'XNVRMAP1'))
        with self.assertRaisesRegex(SystemExit, 'NVRAM binding requires'):
            self.stage(base)
        self.binding.write_bytes(binding_bytes(lba=LBA + 1))
        with self.assertRaisesRegex(SystemExit, 'NVRAM binding requires'):
            self.stage(base)
        self.binding.write_bytes(binding_bytes())
        with self.assertRaisesRegex(SystemExit, 'NVRAM binding requires'):
            self.stage(base, kc=b'\xcf\xfa\xed\xfe no marker')
        with self.assertRaisesRegex(SystemExit, 'NVRAM binding requires'):
            self.stage(base, line=LINE.replace('data-persist=2', 'data-persist=0'))
        with self.assertRaises(FileNotFoundError):
            self.stage(base, binding=self.directory / 'missing.bin')


# The host's real records, named by the environment (the test is skipped without them): PIANO_RELEASE_LEDGER_ROOT
# (out/persistent: <serial>/installed.json, nvram-binding.bin and the installed Path B ESPs) and
# PIANO_RELEASE_STEP15_KIT (the sealed out/step36p15).
PERSISTENT = Path(os.environ.get('PIANO_RELEASE_LEDGER_ROOT', '/nonexistent'))
STEP15 = Path(os.environ.get('PIANO_RELEASE_STEP15_KIT', '/nonexistent')) / 'inst-s36p15'
ROOT = COMPOSE['ROOT']
# The unit serials (the ledger folder names) are private: PIANO_PAD1_SERIAL / PIANO_PAD2_SERIAL from the environment or
# ~/.config/piano/env, read by the compose script's own unit_serial(); without them this real-records test is skipped.
def real_units():
    try:
        return {pad: COMPOSE['unit_serial'](pad) for pad in ('pad1', 'pad2')}
    except SystemExit:
        return {}


REAL = real_units()


@unittest.skipUnless(shutil.which('mtype') and STEP15.is_dir() and REAL and all(
    (PERSISTENT / serial / f'esp-s36p25-{pad}-k407eba08-pathb.img').is_file() for pad, serial in REAL.items()),
    'PIANO_RELEASE_STEP15_KIT and PIANO_RELEASE_LEDGER_ROOT name the real records')
class RealPathB(unittest.TestCase):
    """On the real units' records: the forward ADT re-stages the installed 120-byte handoff byte for byte, and the
    Step 3.6.15 ADT staged with the ledger's binding is exactly the installed Path B ADT."""

    def test_each_unit(self):
        for pad, serial in REAL.items():
            with self.subTest(pad=pad):
                old_meta = json.loads((STEP15 / f'persist/{pad}/esp-s36p15-{pad}-kf7267aa9.json').read_text())
                folder = STEP15 / f'esp/{pad}/kf7267aa9'
                old_adt, old_menu = (folder / 'kernel.macho.adt').read_bytes(), (folder / 'unixnu.toml').read_bytes()
                pathb = PERSISTENT / serial / f'esp-s36p25-{pad}-k407eba08-pathb.img'
                installed_adt = subprocess.check_output(['mtype', '-i', pathb, '::/' + ROOT + '.adt'])
                kc = subprocess.check_output(['mtype', '-i', pathb, '::/' + ROOT])
                binding = PERSISTENT / serial / 'nvram-binding.bin'
                new_menu, lines = COMPOSE['forward_menu'](old_menu)
                line = lines['macos-27.3']
                self.assertTrue(line.startswith('validation_disables=0x800 ') and len(line.encode()) <= 1023)
                staged, record, handoff = COMPOSE['stage_path_b'](old_adt, binding, old_meta['seed'],
                                                                  old_meta['store'], line, kc)
                self.assertEqual(staged, installed_adt)
                self.assertEqual(handoff, COMPOSE['installed_handoff'](installed_adt))
                forward = COMPOSE['forward_adt'](old_adt, line, COMPOSE['MTHP_DEFAULT'])
                staged, record, handoff = COMPOSE['stage_path_b'](forward, binding, old_meta['seed'],
                                                                  old_meta['store'], line, kc)
                self.assertEqual(handoff, COMPOSE['installed_handoff'](installed_adt))
                self.assertEqual(len(handoff), 120)
                tail = BOOT_ARGS.sets(staged)['piano-boot-args-macos'].split()
                keys = ('piano-oryon-prime-pull', 'piano-cpufreq-schedutil', 'piano-vm-mthp64k')
                self.assertEqual([w for w in tail if w.startswith(keys)],
                                 ['piano-oryon-prime-pull=1', 'piano-cpufreq-schedutil=1', 'piano-vm-mthp64k=1'])
                merged, status = BOOT_ARGS.merged(line, staged)
                self.assertEqual(status, 'appended')
                self.assertLessEqual(len(merged), BOOT_ARGS.MERGED_MAX)


class UnitIdentity(unittest.TestCase):
    """Step 3.6.27: the unit Mac identity placed on the carried forward ADT, proven against the identity-free ADT."""
    # made-up values of the file's formats (tooling/identity/unit_identity.py), not any unit's
    VALUES = {('', 'serial-number'): b'C02XK1ZZQ9\0', ('', 'mlb-serial-number'): b'C02123400Q9ABCDEF\0',
              ('chosen', 'piano-unit-rom'): b'001122334455\0'}
    FILE = ('serial-number = "C02XK1ZZQ9"\nmlb-serial-number = "C02123400Q9ABCDEF"\n'
            'platform-uuid = "00000000-0000-4000-8000-000000000001"\nrom = "001122334455"\n')

    def adt(self, serial=b'SHARED11CHR\0'):
        boot_args = COMPOSE['boot_args']
        root = boot_args.load(boot_args.tiny_adt())
        root[0].append(['serial-number', len(serial), serial, None])
        return boot_args.serialize(root)

    def test_placed_and_nothing_else(self):
        plain = self.adt()
        placed = COMPOSE['with_unit_identity'](plain, self.VALUES)
        record = COMPOSE['identity_record'](placed, self.VALUES, plain)
        self.assertEqual(record['/serial-number'], {'present': True, 'bytes': 11, 'replaced_existing': True})
        self.assertEqual(record['/mlb-serial-number'], {'present': True, 'bytes': 18})
        self.assertEqual(record['/chosen/piano-unit-rom'], {'present': True, 'bytes': 13})
        self.assertTrue(record['other_bytes_identical'])
        self.assertNotIn('C02XK1ZZQ9', json.dumps(record))

    def test_a_stray_change_is_refused(self):
        plain = self.adt()
        placed = COMPOSE['with_unit_identity'](self.adt(serial=b'OTHER000000\0'), self.VALUES)
        placed = COMPOSE['with_unit_identity'](placed, {('chosen', 'stray'): b'x\0', **self.VALUES})
        with self.assertRaises(SystemExit):
            COMPOSE['identity_record'](placed, self.VALUES, plain)

    def test_a_placeholder_is_refused(self):
        boot_args = COMPOSE['boot_args']
        root = boot_args.load(self.adt())
        root[0].append(['mlb-serial-number', 0x80000000 | 18, bytes(18), None])
        with self.assertRaises(SystemExit):
            COMPOSE['with_unit_identity'](boot_args.serialize(root), self.VALUES)

    def test_a_new_unit_gets_its_own_chip_identity_and_an_installed_one_keeps_it(self):
        boot_args = COMPOSE['boot_args']
        root = boot_args.load(self.adt())
        shared = (0x47554e5941480001).to_bytes(8, 'little')
        boot_args.chosen(root)[0].append(['unique-chip-id', 8, shared, None])
        plain = boot_args.serialize(root)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'mac-identity.toml'
            for text, expected in ((self.FILE, shared), (self.FILE + 'unique-chip-id = "0123456789abcdef"\n',
                                                         bytes.fromhex('efcdab8967452301'))):
                path.write_text(text)
                path.chmod(0o600)
                values = COMPOSE['unit_identity_values'](path)
                placed = COMPOSE['with_unit_identity'](plain, values)
                chip = COMPOSE['adt_prop'](boot_args.chosen(boot_args.load(placed)), 'unique-chip-id')
                self.assertEqual((chip[1], chip[2]), (8, expected))
                record = COMPOSE['identity_record'](placed, values, plain)
                self.assertTrue(record['other_bytes_identical'])
                self.assertNotIn('0123456789abcdef', json.dumps(record))

    def test_a_carried_adt_gains_the_board_facts(self):
        boot_args = COMPOSE['boot_args']
        facts = COMPOSE['BOARD_FACTS']
        self.assertIn(('product', 'udid-version', 2), facts)
        with open(Path(COMPOSE['__file__']).parents[2] / 'configs/k273-adt.toml', 'rb') as f:
            config = tomllib.load(f)['adt']
        root = boot_args.load(self.adt())
        with self.assertRaises(SystemExit):
            COMPOSE['with_board_facts'](boot_args.serialize(root))   # no /product: not a tablet's ADT
        nodes = {name: [[['name', len(name) + 1, name.encode() + b'\0', None], ['other', 4, b'\1\0\0\0', None]], []]
                 for name, _, _ in facts}
        root[1].extend(nodes.values())
        plain = boot_args.serialize(root)
        for name, key, number in facts:
            self.assertEqual(config[name]['u32'][key], number)
            nodes[name][0].append([key, 4, number.to_bytes(4, 'little'), None])
        self.assertEqual(COMPOSE['with_board_facts'](plain), boot_args.serialize(root))
        self.assertEqual(COMPOSE['with_board_facts'](boot_args.serialize(root)), boot_args.serialize(root))

    def test_a_readable_file_is_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'mac-identity.toml'
            path.write_text('serial-number = "C02XK1ZZQ9"\n')
            path.chmod(0o644)
            with self.assertRaises(SystemExit) as raised:
                COMPOSE['unit_identity_values'](path)
            self.assertIn('mode 0600', str(raised.exception))


# ---- the loader kit (Step 3.6.BOOT_LOGO_STEP on): the logo on the forward ESP, the loader's firmware volume ------------------
import base64
import re
import zlib

BOOT_LOGO = COMPOSE.get('boot_logo')
LOGO_FILE = COMPOSE.get('logo_file')
LOGO_PATH = COMPOSE.get('BOOT_LOGO_PATH', 'EFI/UniXNU/boot-logo.bin')
LOGO_STEP = COMPOSE.get('BOOT_LOGO_STEP', 0)


def pblg(width=7, height=5, pixels=None, **field):
    """A made-up PBLG bitmap in generate-boot-logo.js's format (a white frame): no one's artwork. FIELD overrides a header
    field of the same name."""
    if pixels is None:
        pixels = bytes(255 if x in (0, width - 1) or y in (0, height - 1) else 0
                       for y in range(height) for x in range(width))
    header = dict(magic=b'PBLG', version=1, width=width, height=height, fmt=1, stride=width,
                  length=len(pixels), crc=zlib.crc32(pixels))
    header.update(field)
    return struct.pack('<4s7I', *(header[name] for name in
                                  ('magic', 'version', 'width', 'height', 'fmt', 'stride', 'length', 'crc'))) + pixels


def esp_image(path, files):
    """An 80 MiB FAT32 image at PATH holding FILES ({ESP path: bytes}), as the fixtures above are made."""
    with path.open('wb') as stream:
        stream.truncate(80 << 20)
    subprocess.run(['mformat', '-i', path, '-F', '-c', '1', '::'], check=True)
    made = set()
    for name, data in files.items():
        parts = Path(name).parts
        for depth in range(1, len(parts)):
            folder = '/'.join(parts[:depth])
            if folder not in made:
                subprocess.run(['mmd', '-i', path, f'::/{folder}'], check=True)
                made.add(folder)
        source = path.with_name(path.name + '.' + parts[-1])
        source.write_bytes(data)
        subprocess.run(['mcopy', '-i', path, source, f'::/{name}'], check=True)
        source.unlink()
    return path


class BootLogoFile(unittest.TestCase):
    """boot_logo: the record of the file generate-boot-logo.js writes; pad_install.py's validator and the composer agree."""

    def test_the_record(self):
        logo = pblg(153, 188)
        self.assertEqual(BOOT_LOGO(logo), {'path': LOGO_PATH, 'sha256': hashlib.sha256(logo).hexdigest(),
                                           'bytes': 32 + 153 * 188, 'width': 153, 'height': 188})
        self.assertEqual((COMPOSE.get('BOOT_LOGO_BYTES'), COMPOSE.get('FD_NAME')), (32 + 1024 * 1024, 'piano-uefi-A-bundled.fd'))
        self.assertEqual(COMPOSE.get('FD_STAMPS'), ('ram-payload-first', 'ram-window', 'memory-plan'))

    def test_the_installer_stager_agrees_on_every_file(self):
        try:
            sys.path.insert(0, str(COMPOSE['REPO'] / 'tooling/w49-ultimate-installer'))
            import pad_install
        except ImportError as error:
            self.skipTest(f'pad_install.py does not import here: {error}')
        wide = pblg(1024, 1)
        for good, logo in enumerate((pblg(), wide, pblg(1, 1, b'\xff')), 1):
            with self.subTest(logo=good):
                self.assertEqual(BOOT_LOGO(logo)['sha256'], hashlib.sha256(logo).hexdigest())
                sent = f'BOOT_LOGO {hashlib.sha256(logo).hexdigest()}\n{base64.b64encode(logo).decode()}\nBOOT_LOGO_END\n'
                self.assertEqual(pad_install.boot_logo_result(sent), (logo, BOOT_LOGO(logo)['sha256']))
        refused = {'format': pblg(fmt=2), 'stride': pblg(stride=8), 'crc': pblg(crc=0), 'version': pblg(version=2),
                   'magic': pblg(magic=b'XBLG'), 'length': pblg(length=3), 'truncated': pblg()[:-1], 'header only': b'PBLG',
                   'empty': b'', 'too wide': pblg(1025, 1), 'too tall': pblg(1, 1025)}
        for name, logo in refused.items():
            with self.subTest(logo=name):
                with self.assertRaises(SystemExit):
                    BOOT_LOGO(logo)
                with self.assertRaises(ValueError):
                    pad_install.boot_logo_result(
                        f'BOOT_LOGO {hashlib.sha256(logo).hexdigest()}\n{base64.b64encode(logo).decode()}\nBOOT_LOGO_END\n')


@unittest.skipUnless(shutil.which('mformat') and shutil.which('mcopy') and shutil.which('mtype'), 'mtools')
class BootLogoOnEsp(unittest.TestCase):
    """From the loader step on the forward ESP carries EFI/UniXNU/boot-logo.bin beside the pinned firmware additions."""

    def setUp(self):
        self.directory = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.directory)
        self.image = self.directory / 'esp.img'
        self.payload = b'kernel fixture\n'
        esp_image(self.image, {'EFI/UniXNU/Payloads/k273/kernel.macho': self.payload})
        self.logo = pblg()

    def files(self):
        read = COMMON.fat32_read(self.image)
        self.assertEqual(read['problems'], [])
        return read['files']

    def test_added_with_the_firmware_and_read_back(self):
        before = self.files()
        self.assertEqual(LOGO_FILE(before), (None, None))
        ADD(self.image, {f'{ESP}/PianoAudio/mic-ns.bin': PRIVATE, LOGO_PATH: self.logo})
        after = self.files()
        self.assertEqual(after, {**before, f'{ESP}/PianoAudio/mic-ns.bin': PRIVATE, LOGO_PATH: self.logo})
        self.assertEqual(LOGO_FILE(after), (LOGO_PATH, self.logo))
        self.assertEqual(BOOT_LOGO(LOGO_FILE(after)[1])['sha256'], hashlib.sha256(self.logo).hexdigest())
        read = subprocess.run(['mtype', '-i', self.image, '::/' + LOGO_PATH], capture_output=True, check=True)
        self.assertEqual(read.stdout, self.logo)
        check = subprocess.run(['/sbin/fsck_msdos', '-n', self.image], capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
        self.assertNotIn('MODIFIED', check.stdout + check.stderr)
        # The logo is written once: a forward ESP never carries two of them.
        with self.assertRaises(AssertionError):
            ADD(self.image, {LOGO_PATH: pblg(3, 3)})


@unittest.skipUnless(shutil.which('mformat') and shutil.which('mcopy'), 'mtools')
class LogoDerivative(unittest.TestCase):
    """The ledger may name a logo ESP: an admissible installed ESP plus the boot logo and nothing else (the 2026-12-17 writes)."""

    def setUp(self):
        self.directory = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.directory)
        self.payload = b'kernel fixture\n'
        self.base = esp_image(self.directory / 'esp-s36p76-pad1-k11111111.img',
                              {'EFI/UniXNU/Payloads/k273/kernel.macho': self.payload,
                               'EFI/UniXNU/unixnu.toml': b'# menu\n'})
        self.admissible = [{'image': self.base.name, 'sha256': hashlib.sha256(self.base.read_bytes()).hexdigest()}]
        self.logo = pblg()
        self.ledger = {'image': 'esp-s36p76-pad1-k11111111-logo.img', 'sha256': '0' * 64}

    def derivative(self, changed=None, logo=None):
        """(image, record): a copy of the base with the logo (LOGO) mcopy'd in, and files of CHANGED ({path: bytes}) replaced;
        the record beside it as the 2026-12-17 writes left it."""
        logo = self.logo if logo is None else logo
        image = self.directory / self.ledger['image']
        shutil.copyfile(self.base, image)
        source = self.directory / 'staged'
        for name, data in {LOGO_PATH: logo, **(changed or {})}.items():
            source.write_bytes(data)
            subprocess.run(['mcopy', '-o', '-i', image, source, f'::/{name}'], check=True)
        self.ledger['sha256'] = hashlib.sha256(image.read_bytes()).hexdigest()
        record = dict(self.ledger, files={}, boot_logo={'base': dict(self.admissible[0]),
                                                        'sha256': hashlib.sha256(logo).hexdigest()})
        return image, record

    def check(self, image, record, ledger=None):
        return COMPOSE['check_logo_derivative'](image, ledger or self.ledger, record, self.base)

    def test_the_record_is_admitted_over_its_base(self):
        image, record = self.derivative()
        found = COMPOSE['logo_derivative'](record, self.ledger, self.admissible + [{'image': 'older.img', 'sha256': 'a' * 64}])
        self.assertEqual(found, (self.admissible[0], record['boot_logo']['sha256']))
        # pad_install.py's own record shape: the base's SHA-256 and directory, no image name, the image called esp.img.
        ledger = dict(self.ledger, image='esp.img')
        pad_install = dict(record, image='esp.img', boot_logo={'base': {'directory': '/x', 'sha256': self.admissible[0]['sha256']},
                                                               'sha256': record['boot_logo']['sha256']})
        self.assertEqual(COMPOSE['logo_derivative'](pad_install, ledger, self.admissible)[0], self.admissible[0])

    def test_the_image_holds_the_base_and_the_logo_and_nothing_else(self):
        image, record = self.derivative()
        self.assertEqual(self.check(image, record), self.logo)
        image, record = self.derivative(changed={'EFI/UniXNU/Payloads/k273/kernel.macho': b'another kernel\n'})
        with self.assertRaisesRegex(SystemExit, 'files other than'):
            self.check(image, record)
        image, record = self.derivative(logo=pblg(3, 3))
        self.assertEqual(self.check(image, record), pblg(3, 3))   # the logo the record names, whatever it is
        record['boot_logo']['sha256'] = hashlib.sha256(self.logo).hexdigest()
        with self.assertRaisesRegex(SystemExit, 'is not the logo its build record names'):
            self.check(image, record)
        with self.assertRaisesRegex(SystemExit, 'differs from its record'):
            self.check(image, record, dict(self.ledger, sha256='f' * 64))

    def test_refusals(self):
        _, record = self.derivative()
        with self.assertRaisesRegex(SystemExit, 'does not describe'):
            COMPOSE['logo_derivative'](record, dict(self.ledger, sha256='f' * 64), self.admissible)
        with self.assertRaisesRegex(SystemExit, 'does not describe'):
            COMPOSE['logo_derivative'](dict(record, image='another-name.img'), self.ledger, self.admissible)
        with self.assertRaisesRegex(SystemExit, 'not an installed ESP this kit admits'):
            COMPOSE['logo_derivative'](record, self.ledger, [{'image': 'other.img', 'sha256': 'b' * 64}])
        for not_logo in ({}, {'boot_logo': 'x'}, {'boot_logo': {'sha256': 'c' * 64}}, {'boot_logo': {'base': {}, 'sha256': 'c' * 64}},
                         dict(record, boot_logo={'sha256': 'short'}), dict(record, boot_logo=None)):
            with self.subTest(record=not_logo):
                self.assertIsNone(COMPOSE['logo_derivative'](not_logo, self.ledger, self.admissible))


class FirmwareVolume(unittest.TestCase):
    """The kit's firmware volume is the loader's: its build directory (the FD and the three stamps naming its SHA-256)."""

    def folder(self, drop=(), **stamps):
        folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, folder)
        source = folder / 'piano-uefi-A-bundled.fd'
        source.write_bytes(b'firmware volume fixture\n' * 64)
        checksum = hashlib.sha256(source.read_bytes()).hexdigest()
        for name, text in {'ram-payload-first': f'{checksum}\n', 'ram-window': f'{checksum} 0x340000000\n',
                           'memory-plan': f'{checksum} 1\n', **stamps}.items():
            if name not in drop:
                (folder / f'{source.name}.{name}').write_text(text)
        return folder, source, checksum

    def test_the_record(self):
        folder, source, checksum = self.folder()
        self.assertEqual(COMPOSE['firmware_volume'](folder), (source, {
            'sha256': checksum, 'memory_plan': True, 'ram_payload_first': True, 'ram_window': 0x340000000,
            'path': str(source)}))

    def test_refusals(self):
        for drop, stamps, message in (
            ((), {'memory-plan': '0' * 64 + ' 1\n'}, 'does not name the FD'),
            (('ram-window',), {}, 'is not a firmware volume build directory'),
            ((), {'ram-window': '0' * 64 + ' 1\n'}, 'does not name the FD'),
        ):
            with self.subTest(drop=drop, stamps=stamps):
                folder, _, _ = self.folder(drop, **stamps)
                with self.assertRaisesRegex(SystemExit, message):
                    COMPOSE['firmware_volume'](folder)
        folder, source, _ = self.folder()
        with self.assertRaisesRegex(SystemExit, 'is not a firmware volume build directory'):
            COMPOSE['firmware_volume'](source)
        with self.assertRaisesRegex(SystemExit, 'is not a firmware volume build directory'):
            COMPOSE['firmware_volume'](folder / 'missing')


class LoaderKitOptions(unittest.TestCase):
    """The composer's gate from the loader step on: every unit names its signed loader, and the kit's FD is the loader's."""

    def step(self, step, *argv):
        """--step STEP with what its table row needs besides (--audited-kc-dir, the installed predecessor's --stepN)."""
        prior = COMPOSE['INSTALLED_PREDECESSOR'].get(step)
        return ['--step', str(step), '--audited-kc-dir', 'k'] + ([f'--step{prior}', 'x'] if prior and prior != 15 else []) + list(argv)

    def compose(self, *argv):
        return subprocess.run([sys.executable, '-B', str(COMPOSER), *argv, 'p', 'o', 'l', 'a', 'b'],
                              capture_output=True, text=True)

    def test_before_the_loader_step_the_options_are_refused(self):
        # The step before the loader's (registered in every lineage) with all a kit of it needs.
        before = ['--pads', 'pad1', '--selector-v2', 'pad1=s']
        for option in (['--boot-logo', 'pad1=l'], ['--selector-key', 'pad1=k'], ['--firmware-volume', 'd']):
            with self.subTest(option=option[0]):
                result = self.compose(*self.step(LOGO_STEP - 1, *before, *option))
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(f'{option[0]} is for Step 3.6.{LOGO_STEP} on', result.stderr)

    def test_the_loader_step_needs_its_loader_and_its_firmware_volume(self):
        # loader_gate as the option gate calls it: the step need not be registered in this lineage's tables.
        gate = COMPOSE['loader_gate']
        self.assertGreaterEqual(LOGO_STEP, COMPOSE['SELECTOR_INSTALLED_STEP'])
        text = f'Step 3.6.{LOGO_STEP} on: '
        no_loader = text + '--selector-v2 names the signed loader boot_a of every unit of --pads'
        no_volume = text + "--firmware-volume names the loader's FD build directory"
        for step, pads, selectors, volume, message in (
            (LOGO_STEP, ['pad1'], {}, Path('d'), no_loader),
            (LOGO_STEP, ['pad1'], {}, None, no_loader),
            (LOGO_STEP, ['pad1'], {'pad1': 's'}, None, no_volume),
            (LOGO_STEP + 1, ['pad1', 'pad2'], {'pad1': 's'}, Path('d'), no_loader),
            (LOGO_STEP, ['pad1', 'pad2'], {'pad2': 's'}, Path('d'), no_loader),
            (LOGO_STEP, ['pad1'], {'pad2': 's'}, Path('d'), no_loader),
        ):
            with self.subTest(step=step, pads=pads, selectors=sorted(selectors), volume=volume):
                self.assertEqual(gate(step, pads, selectors, volume), message)
        for step in range(16, LOGO_STEP):
            self.assertIsNone(gate(step, ['pad1'], {}, None))
        self.assertIsNone(gate(LOGO_STEP, ['pad1'], {'pad1': 's'}, Path('d')))
        self.assertIsNone(gate(LOGO_STEP + 1, ['pad1', 'pad2'], {'pad1': 's', 'pad2': 't'}, Path('d')))

    def test_the_options_refuse_a_unit_outside_pads(self):
        for option in (['--boot-logo', 'pad3=l'], ['--selector-key', 'pad3=k']):
            with self.subTest(option=option[0]):
                result = self.compose(*self.step(LOGO_STEP - 1, '--pads', 'pad1', '--selector-v2', 'pad1=s', *option))
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(f'{option[0]} PAD=VALUE with PAD one of --pads', result.stderr)

    def test_the_gate_is_bound(self):
        compose = COMPOSER.read_text()
        for bound in ('refusal = loader_gate(args.step, pads, selectors, args.firmware_volume)',
                      'if args.step >= FORWARD_BOOT_STEP and fd_entry is None:', 'added[BOOT_LOGO_PATH] = logo',
                      'verify_boot(args.avbtool, args.android_boot, keys[pad].resolve() if pad in keys else pubkey, candidate,',
                      "old_pins['selector_v2']['previous'] = previous", "pins['fd_sha256'] = fd_entry['sha256']",
                      'logo, source = carried_logo, f\'the installed ESP {ledger["image"]}\'',
                      'installed_image = args.ledger_root / serial / ledger[\'image\']'):
            self.assertIn(bound, compose)

    @unittest.skipUnless(str(LOGO_STEP) in re.search(r"--step', type=int, choices=\(([^)]*)\)", COMPOSER.read_text())[1].split(', '),
                         f'Step 3.6.{LOGO_STEP} is not registered in this lineage (the step\'s register script adds it)')
    def test_the_gate_passes_with_the_loader_its_volume_and_its_logo(self):
        result = self.compose(*self.step(LOGO_STEP, '--pads', 'pad1', '--selector-v2', 'pad1=s', '--firmware-volume', 'd',
                                         '--boot-logo', 'pad1=l', '--selector-key', 'pad1=k'))
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn('is for Step 3.6.', result.stderr)
        self.assertNotIn(f'Step 3.6.{LOGO_STEP} on: ', result.stderr)
        self.assertIn('FileNotFoundError', result.stderr)

        compose = COMPOSER.read_text()
        for bound in ('if args.step >= FORWARD_BOOT_STEP and fd_entry is None:', 'added[BOOT_LOGO_PATH] = logo',
                      'verify_boot(args.avbtool, args.android_boot, keys[pad].resolve() if pad in keys else pubkey, candidate,',
                      "old_pins['selector_v2']['previous'] = previous", "pins['fd_sha256'] = fd_entry['sha256']",
                      'logo, source = carried_logo, f\'the installed ESP {ledger["image"]}\''):
            self.assertIn(bound, compose)


class CarriedLogoName(unittest.TestCase):
    """The rehearsal on the real Step 77 release tree (2026-12-19) found `carried`, the logo read out of a ledger logo ESP,
    overwritten by the Path B handoff code's own `carried`: the 120-byte NVRAM handoff was validated as the boot logo."""

    def test_the_logo_a_ledger_esp_carries_has_a_name_of_its_own(self):
        import ast
        main = next(node for node in ast.parse(COMPOSER.read_text()).body if isinstance(node, ast.FunctionDef) and node.name == 'main')
        targets = {}
        for node in ast.walk(main):
            if isinstance(node, ast.Assign):
                for target in node.targets:
                    names = [target] if isinstance(target, ast.Name) else [e for e in getattr(target, 'elts', []) if isinstance(e, ast.Name)]
                    for name in names:
                        targets.setdefault(name.id, []).append(node)
        fed = {name for name, nodes in targets.items()
               if any(isinstance(n.value, ast.Call) and getattr(n.value.func, 'id', '') == 'check_logo_derivative' for n in nodes)}
        self.assertEqual(len(fed), 1, fed)
        for name in fed:
            # assigned from check_logo_derivative once, and from nothing else except its None default
            others = [n for n in targets[name] if not (isinstance(n.value, ast.Call) and getattr(n.value.func, 'id', '') == 'check_logo_derivative')
                      and not (isinstance(n.value, ast.Tuple) or (isinstance(n.value, ast.Constant) and n.value.value is None))]
            self.assertEqual(others, [], f'{name} is assigned elsewhere in main(): the carried logo would be overwritten')


if __name__ == '__main__':
    unittest.main()
