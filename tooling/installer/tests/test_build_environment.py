#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""What build-environment puts in the installation environment: the modules' order, a reproducible archive, sources that load on their own, and
the check of its programs."""
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
BUILD = runpy.run_path(str(HERE.parent / 'build-environment'))


class Environment(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)

    def test_release_archive_sizes_travel_with_the_environment(self):
        sums = self.folder / 'PREBUILT-SHA256SUMS'
        self.assertEqual(BUILD['archive_sizes'](sums), {})
        manifest = self.folder / 'prebuilt-manifest.json'
        manifest.write_text('{"archives":{"kernel":{"filename":"kernel.tar.zst","bytes":123,"extra":true}}}')
        self.assertEqual(BUILD['archive_sizes'](sums), {'kernel.tar.zst': 123})

    def test_charging_policy_module_is_bundled(self):
        self.assertIn('xiaomi_mca', BUILD['MODULES'])
        init = (HERE.parent / 'init').read_text()
        self.assertIn('xiaomi_mca/parameters/', init)
        self.assertIn('echo 500 >"$g/configs/c.1/MaxPower"', init)

    def test_a_busy_processor_does_not_restart_the_tablet_and_the_log_holds_a_storm(self):
        # The release rehearsal builds its own environments: they start as the real one does.
        words, lines = BUILD['CMDLINE'].split(), {}
        for name in ('release/rehearse-release.py', 'release/test-rehearse-release.py'):
            text = (HERE.parents[1] / name).read_text()
            start = text.index("'rdinit=/init ")
            lines[name] = ''.join(re.findall(r"'([^']*)'", text[start:text.index('piano.initrd_sha256', start) + 60])).split()[:-1]   # the digest is each file's own
        self.assertNotIn('softlockup_panic=1', words)
        self.assertLessEqual({'console=tty0', 'panic=10', 'log_buf_len=2M', 'cpuidle.off=1'}, set(words))
        for name, other in lines.items():
            self.assertEqual(other, words, name)

    def test_the_command_line_keeps_text_off_the_start_picture_and_every_message_in_the_logs(self):
        line = BUILD['CMDLINE'].split()
        for word in ('rdinit=/init', 'piano.installer=1', 'console=tty0', 'fbcon=map:1', 'vt.global_cursor_default=0', 'panic=10',
                     'log_buf_len=2M', 'deferred_probe_timeout=-1'):
            self.assertEqual(line.count(word), 1, word)
        self.assertEqual([word for word in line if word.startswith('console=')], ['console=tty0'])
        # A level on the command line would cut what pstore keeps too: it is one for all consoles.
        self.assertFalse([word for word in line if word.split('=')[0] in ('quiet', 'loglevel', 'ignore_loglevel', 'initcall_blacklist')])
        # What boot-hook.py accepts for the vendor's loader, with the digest pack() adds.
        self.assertLess(len(f'{BUILD["CMDLINE"]} piano.initrd_sha256={"0" * 64}'), 512)

    def test_the_picture_is_kept_from_the_first_step_to_the_interface(self):
        init = (HERE.parent / 'init').read_text()
        self.assertLess(init.index('\nkeep-picture '), init.index('/etc/piano-modules-storage'))
        self.assertLess(init.index('piano-setup $code </dev/null'), init.index('keep-picture --text'))
        self.assertEqual(BUILD['PROBES']['keep-picture'], (['--help'], 'usage: keep-picture'))
        # The interface gives the consoles back the level that keep-picture lowered.
        self.assertIn('klogctl(8 ', (HERE.parent / 'ui/main.c').read_text())

    def test_the_driver_the_display_waits_for_comes_after_what_the_display_needs(self):
        order = BUILD['MODULES']
        for name in ('qcom-spmi-adc5-gen3', 'fsa4480', 'pmic_glink', 'ucsi_glink', 'pmic_glink_altmode'):
            self.assertLess(order.index(name), order.index('qcom_q6v5_pas'), name)

    @unittest.skipUnless(shutil.which('dtc') and shutil.which('fdtput'), 'needs dtc and fdtput')
    def test_the_display_driver_waits_for_the_dsps(self):
        tree = """/dts-v1/; / { soc@0 { clocks { phandle = <0x1f>; };
            display-subsystem@ae00000 { compatible = "qcom,sm8750-mdss"; clocks = <0x1f>; };
            remoteproc@6800000 { compatible = "qcom,sm8750-adsp-pas"; %s }; }; };"""
        for given, phandle in (('', '32'), ('phandle = <0x7>;', '7')):
            source, target = self.folder / 'source.dtb', self.folder / 'target.dtb'
            subprocess.run(['dtc', '-q', '-O', 'dtb', '-o', source], input=tree % given, text=True, check=True)
            BUILD['device_tree'](source, target)

            def read(node, name):
                return subprocess.run(['fdtget', '-t', 'u', target, node, name], check=True, capture_output=True, text=True).stdout.strip()
            self.assertEqual(read(BUILD['DISPLAY'], 'access-controllers'), phandle)
            self.assertEqual(read(BUILD['DISPLAY_AFTER'], 'phandle'), phandle)
            self.assertEqual(read(BUILD['DISPLAY_AFTER'], '#access-controller-cells'), '0')
            self.assertEqual(read(BUILD['DISPLAY'], 'clocks'), '31')
        subprocess.run(['dtc', '-q', '-O', 'dtb', '-o', source], input='/dts-v1/; / { soc@0 { }; };', text=True, check=True)
        with self.assertRaises(subprocess.CalledProcessError):
            BUILD['device_tree'](source, target)

    def test_a_module_comes_after_what_it_needs(self):
        needs = dict(wifi='cfg,mhi', cfg='', mhi='bus', bus='', usb='bus')
        modules = {}
        for name, depends in needs.items():
            modules[name] = self.folder / f'{name}.ko'
            modules[name].write_bytes(b'\x7fELF\0license=GPL\0depends=' + depends.encode() + b'\0name=' + name.encode() + b'\0')
        order = [path.stem for path in BUILD['module_order'](modules, ('wifi', 'usb'))]
        self.assertEqual(order, ['cfg', 'bus', 'mhi', 'wifi', 'usb'])

    def test_the_archive_is_reproducible_and_names_no_owner(self):
        root = self.folder / 'root'
        (root / 'bin').mkdir(parents=True)
        (root / 'bin/busybox').write_bytes(b'busybox')
        (root / 'bin/busybox').chmod(0o755)
        (root / 'bin/sh').symlink_to('busybox')
        archives = []
        for stamp in (1, 1000000):
            os.utime(root / 'bin/busybox', (stamp, stamp))
            BUILD['newc'](root, self.folder / 'archive')
            archives.append((self.folder / 'archive').read_bytes())
        self.assertEqual(*archives)
        self.assertEqual(archives[0][:6], b'070701')
        for text in (b'bin/busybox\0', b'bin/sh\0', b'TRAILER!!!\0'):
            self.assertIn(text, archives[0])
        fields = [int(archives[0][at:at + 8], 16) for at in range(6, 110, 8)]
        self.assertEqual(fields[2:4], [0, 0])   # uid, gid

    def test_the_environments_sources_load_the_installer_without_the_repository(self):
        copy = self.folder / 'src'
        for path in BUILD['source_files']():
            target = copy / path.relative_to(BUILD['REPO'])
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, target)
        logo = (copy / 'tooling/installer/boot-logo.pblg').read_bytes()
        validator = runpy.run_path(str(BUILD['REPO'] / 'tooling/release/loader-kit/boot-logo.py'))
        validator['validate'](logo)
        self.assertEqual((min(logo[32:]), max(logo[32:])), (0, 255))
        self.assertTrue((copy / 'tooling/userland/piano-keyboard-type.sh').is_file())
        # Up to the cryptography package, which a computer that runs the tests may not have.
        code = BUILD['PYTHON_CHECK'].split('from cryptography')[0].replace('/opt/piano/src', str(copy))
        result = subprocess.run([sys.executable, '-B', '-I', '-c', code], capture_output=True, text=True, cwd=self.folder)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])

    @unittest.skipUnless(shutil.which('llvm-readelf'), 'needs llvm-readelf')
    def test_a_program_that_could_not_start_is_refused(self):
        root = self.folder / 'root'
        for name in ('bin', 'lib/aarch64-linux-gnu', 'usr/bin', 'opt'):
            (root / name).mkdir(parents=True)

        def program(name, text):
            (root / name).write_text(text)
            (root / name).chmod(0o755)
        program('bin/sh', 'shell')
        program('bin/tool', '#!/bin/sh\n')
        program('opt/android', '#!/system/bin/sh\n')   # for Android's shell, by that line
        BUILD['runnable'](root)
        program('bin/other', '#!/usr/bin/env python3\n')
        with self.assertRaisesRegex(ValueError, 'interpreter usr/bin/env missing'):
            BUILD['runnable'](root)
        program('usr/bin/env', 'env')
        with self.assertRaisesRegex(ValueError, 'interpreter bin/python3 or usr/bin/python3 missing'):
            BUILD['runnable'](root)
        (root / 'bin/other').chmod(0o644)
        with self.assertRaisesRegex(ValueError, 'other is not executable'):
            BUILD['runnable'](root)


    def test_apfs_vm_import_is_not_shadowed_by_build_inputs(self):
        repo = BUILD['REPO']
        code = (
            f"import sys; sys.path[:0] = [{str(repo)!r}, {str(repo / 'tooling/installer')!r}, "
            f"{str(repo / 'tooling/build/support')!r}, {str(repo / 'tooling/persist/volumes')!r}]; "
            "import build_inputs; from tooling.persist.volumes import apfs_vm; "
            "import tomllib; from pathlib import Path; "
            f"assert Path(apfs_vm.__file__).resolve() == Path({str(repo / 'tooling/persist/volumes/apfs_vm.py')!r}).resolve(); "
            f"assert Path(apfs_vm.LOCK).resolve() == Path({str(repo / 'tooling/persist/volumes/image-tools.lock.toml')!r}).resolve(); "
            "lock = tomllib.loads(Path(apfs_vm.LOCK).read_text()); "
            "assert len(lock['apfsprogs']['patches']) == 3; "
            "assert len(lock['linux-apfs-rw']['patches']) == 2"
        )
        result = subprocess.run([sys.executable, '-B', '-I', '-c', code], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])


if __name__ == '__main__':
    unittest.main()
