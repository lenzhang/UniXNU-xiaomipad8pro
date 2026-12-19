#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests of the loader-kit tools: no device, no key, no Apple artwork (the logo here is a synthetic bitmap)."""
import base64
import hashlib
import importlib.util
import os
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent


def load(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), HERE / f'{name}.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


boot_logo, patch_run, verify, patch_seal = load('boot-logo'), load('patch-run-compose'), load('verify-loader-kit'), load('patch-seal')


def pblg(width=4, height=3, **override):
    bitmap = bytes(i % 251 for i in range(width * height))
    fields = dict(magic=b'PBLG', version=1, width=width, height=height, fmt=1, stride=width, length=width * height,
                  crc=zlib.crc32(bitmap))
    fields.update(override)
    return struct.pack('<4s7I', *fields.values()) + bitmap


def transport(data, digest=None):
    body = base64.encodebytes(data).decode()
    return f'BOOT_LOGO {digest or hashlib.sha256(data).hexdigest()}\n{body}\nBOOT_LOGO_END\n'


class BootLogo(unittest.TestCase):
    def test_a_generated_file_is_accepted_with_its_record(self):
        record = boot_logo.validate(pblg())
        self.assertEqual((record['width'], record['height'], record['bytes']), (4, 3, 32 + 12))
        self.assertEqual(record['sha256'], hashlib.sha256(pblg()).hexdigest())

    def test_anything_else_is_refused(self):
        for label, data in (('short', b'PBLG'), ('magic', pblg(magic=b'XXXX')), ('version', pblg(version=2)), ('format', pblg(fmt=2)),
                            ('stride', pblg(stride=5)), ('crc', pblg(crc=1)), ('too large', pblg(width=1025, height=1)),
                            ('trailing byte', pblg() + b'\0'), ('limit', b'\0' * (boot_logo.LIMIT + 1))):
            with self.subTest(label), self.assertRaises(ValueError):
                boot_logo.validate(data)

    def test_the_tablet_reply_is_checked_twice(self):
        self.assertEqual(boot_logo.reply('noise\n' + transport(pblg())), pblg())
        with self.assertRaises(ValueError):
            boot_logo.reply(transport(pblg(), digest='0' * 64))          # the checksum names other bytes
        with self.assertRaises(ValueError):
            boot_logo.reply(transport(b'not a logo at all, 40 bytes of text....'))   # checksummed, but no PBLG file
        with self.assertRaises(ValueError):
            boot_logo.reply('BOOT_LOGO ' + 'a' * 64 + '\nAAAA\n')       # no end marker

    def test_fetch_runs_the_remote_shell_and_writes_the_file_0600(self):
        with tempfile.TemporaryDirectory() as scratch:
            scratch = Path(scratch)
            ssh = scratch / 'fake-ssh.sh'    # stands in for `ssh unit`: the remote shell arrives as the last argument
            ssh.write_text('#!/bin/sh\ncat > /dev/null\ncat "$(dirname "$0")/reply.txt"\n')
            (scratch / 'reply.txt').write_text(transport(pblg()))
            out = scratch / 'boot-logo.bin'
            record = boot_logo.fetch(f'sh {ssh}', out, False, 30)
            self.assertEqual(out.read_bytes(), pblg())
            self.assertEqual(stat.S_IMODE(out.stat().st_mode), 0o600)
            self.assertEqual(record['sha256'], hashlib.sha256(pblg()).hexdigest())
            with self.assertRaises(SystemExit):                         # an existing file is replaced only with --force
                boot_logo.fetch(f'sh {ssh}', out, False, 30)
            (scratch / 'reply.txt').write_text(transport(pblg(width=2, height=2)))
            boot_logo.fetch(f'sh {ssh}', out, True, 30)
            self.assertEqual(out.read_bytes(), pblg(width=2, height=2))

    def test_a_failing_or_garbled_tablet_leaves_no_file(self):
        with tempfile.TemporaryDirectory() as scratch:
            scratch = Path(scratch)
            out = scratch / 'boot-logo.bin'
            (scratch / 'bad.sh').write_text('#!/bin/sh\ncat > /dev/null\necho "no glyph" ; exit 0\n')
            with self.assertRaises(SystemExit):
                boot_logo.fetch(f'sh {scratch / "bad.sh"}', out, False, 30)
            (scratch / 'fail.sh').write_text('#!/bin/sh\ncat > /dev/null\nexit 255\n')
            with self.assertRaises(SystemExit):
                boot_logo.fetch(f'sh {scratch / "fail.sh"}', out, False, 30)
            self.assertEqual(list(scratch.glob('boot-logo.bin*')), [])

    def test_the_remote_shell_is_the_one_pad_install_stages_the_logo_with(self):
        text = (HERE.parents[1] / 'w49-ultimate-installer/pad_install.py').read_text()
        for line in boot_logo.REMOTE_SHELL.strip().splitlines()[1:]:
            self.assertIn(line.strip(), text, line)


SCRIPT = """#!/bin/bash
set -uo pipefail
python3 tooling/release/compose-step36p16.py --step 77 --predecessor-step 76 --step76 out/step36p76-pad1 \\
  --pads pad1 --unit-identity pad1=/x/mac-identity.toml \\
  --selector-v2 pad1=/old/boot-piano-selector-v2-pad1-1213-signed.img \\
  /base out/step36p77-pad1 /ledger /avb /android
"""


class PatchRunCompose(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        root = Path(self.dir.name)
        self.files = {name: root / name for name in ('loader.img', 'key.pem', 'logo.bin')}
        for path in self.files.values():
            path.write_bytes(b'x')
        (root / 'fd').mkdir()
        (root / 'fd/piano-uefi-A-bundled.fd').write_bytes(b'fd')
        self.root = root

    def tearDown(self):
        self.dir.cleanup()

    def patched(self, text=SCRIPT, **kwargs):
        loaders, keys, logos = ({'pad1': self.files[n]} for n in ('loader.img', 'key.pem', 'logo.bin'))
        return patch_run.patch(text, loaders, kwargs.get('keys', keys), kwargs.get('logos', logos), self.root / 'fd')

    def test_the_unit_takes_its_loader_key_logo_and_the_kit_the_firmware_volume(self):
        text = self.patched()
        self.assertIn(f'--selector-v2 pad1={self.files["loader.img"]} --selector-key pad1={self.files["key.pem"]} '
                      f'--boot-logo pad1={self.files["logo.bin"]} --firmware-volume {self.root / "fd"}', text)
        self.assertNotIn('1213', text)
        self.assertEqual(text.count('--firmware-volume'), 1)
        self.assertTrue(text.rstrip().endswith('/base out/step36p77-pad1 /ledger /avb /android'))
        subprocess.run(['bash', '-n'], input=text, text=True, check=True)

    def test_a_second_run_changes_nothing(self):
        once = self.patched()
        self.assertEqual(self.patched(once), once)

    def test_without_a_logo_the_option_is_left_out(self):
        text = self.patched(logos={})
        self.assertNotIn('--boot-logo', text)
        self.assertIn('--selector-key pad1=', text)

    def test_one_loader_per_unit_of_the_script(self):
        with self.assertRaises(SystemExit):
            patch_run.patch(SCRIPT, {'pad1': self.files['loader.img'], 'pad2': self.files['loader.img']}, {}, {}, self.root / 'fd')
        with self.assertRaises(SystemExit):
            patch_run.patch(SCRIPT, {'pad2': self.files['loader.img']}, {}, {}, self.root / 'fd')
        with self.assertRaises(SystemExit):
            patch_run.patch('python3 compose.py --step 77 a b c\n', {'pad1': self.files['loader.img']}, {}, {}, self.root / 'fd')

    def test_a_key_or_logo_for_a_unit_without_a_loader_is_refused(self):
        with self.assertRaises(SystemExit):
            patch_run.patch(SCRIPT, {'pad1': self.files['loader.img']}, {'pad2': self.files['key.pem']}, {}, self.root / 'fd')

    def test_two_units_each_get_their_own_arguments(self):
        text = SCRIPT.replace('--selector-v2 pad1=/old/boot-piano-selector-v2-pad1-1213-signed.img \\\n',
                              '--selector-v2 pad1=/old/p1.img --selector-v2 pad2=/old/p2.img \\\n')
        both = {'pad1': self.files['loader.img'], 'pad2': self.files['key.pem']}
        result = patch_run.patch(text, both, {'pad2': self.files['key.pem']}, {'pad1': self.files['logo.bin']}, self.root / 'fd')
        self.assertIn(f'--selector-v2 pad1={both["pad1"]} --boot-logo pad1={self.files["logo.bin"]}', result)
        self.assertIn(f'--selector-v2 pad2={both["pad2"]} --selector-key pad2={self.files["key.pem"]}', result)
        self.assertEqual(result.count('--firmware-volume'), 1)


class Register(unittest.TestCase):
    def tree(self, scratch, step_constant=53, choices='16, 17, 52'):
        release = Path(scratch) / 'tooling/release'
        release.mkdir(parents=True)
        (release / 'compose-step36p16.py').write_text(
            f"BOOT_LOGO_STEP = {step_constant}\nparser.add_argument('--step', type=int, choices=({choices}), default=16)\n")
        (release / 'derive-step36p16-installers.py').write_text(f'BOOT_LOGO_STEP = {step_constant}\n')
        return Path(scratch)

    def run_tool(self, repo, step, *options):
        return subprocess.run([sys.executable, '-I', str(HERE / 'register-loader-step.py'), str(step), '--repo', str(repo), *options],
                              capture_output=True, text=True)

    def test_dry_run_names_the_step_and_edits_nothing(self):
        with tempfile.TemporaryDirectory() as scratch:
            repo = self.tree(scratch)
            result = self.run_tool(repo, 52)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('REGISTER-LOADER DRY step=52', result.stdout)
            self.assertIn('BOOT_LOGO_STEP = 53', (repo / 'tooling/release/compose-step36p16.py').read_text())

    def test_an_unregistered_step_is_refused(self):
        with tempfile.TemporaryDirectory() as scratch:
            result = self.run_tool(self.tree(scratch), 78)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('register the package step first', result.stderr)

    def test_a_tree_without_the_loader_commits_is_refused(self):
        with tempfile.TemporaryDirectory() as scratch:
            repo = self.tree(scratch)
            (repo / 'tooling/release/derive-step36p16-installers.py').write_text('x = 1\n')
            result = self.run_tool(repo, 52)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('no single BOOT_LOGO_STEP constant', result.stderr)


class VerifyLoaderKit(unittest.TestCase):
    def test_a_directory_that_is_no_composed_kit_fails_by_name(self):
        with tempfile.TemporaryDirectory() as scratch:
            results = verify.verify(Path(scratch), [], None, verify.REPO)
            self.assertEqual([ok for ok, _ in results], [False])
            self.assertIn('not a composed kit', results[0][1])

    def test_pblg_check_matches_the_generator_format(self):
        self.assertTrue(verify.pblg(pblg()))
        self.assertFalse(verify.pblg(pblg(crc=7)))
        self.assertFalse(verify.pblg(b'PBLG'))


class PatchSeal(unittest.TestCase):
    LINE = "{'signed_sha256': x, 'note': 'installed selector-v2 pad1-1213 (the forward and rollback boot_a), same bytes as S36p76'}\n"

    def test_the_note_names_the_loader_and_what_the_unit_ran_before(self):
        text = patch_seal.patch(self.LINE)
        self.assertNotIn('1213', text)
        pad = {'selector_v2': {'previous': {'image': 'old-selector.img'}}}
        namespace = {'x': 1, 'pad': pad}
        value = eval(text.strip(), namespace)   # the dict literal still evaluates
        self.assertIn('loader boot_a', value['note'])
        self.assertIn('old-selector.img', value['note'])
        self.assertEqual(patch_seal.patch(text), text)

    def test_zero_or_two_notes_are_refused(self):
        for text in ('nothing\n', self.LINE + self.LINE):
            with self.assertRaises(SystemExit):
                patch_seal.patch(text)


if __name__ == '__main__':
    unittest.main()
