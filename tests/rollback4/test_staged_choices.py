#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""stage.py --live --carry: the choices of one build hold in the next one, and a cut run leaves no receipt."""
import contextlib
import io
import json
import os
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).parent))
from support import ScratchTest, fixtures, stage  # noqa: E402

DATA = b'#!/bin/sh\necho addon\n'


class StagedChoices(ScratchTest):
    def setUp(self):
        super().setUp()
        source = lambda name, text: str(fixtures.write(self.tmp / 'src' / name, text, 0o755))
        script = source('run.sh', '#!/bin/sh\necho run\n')
        unit = lambda name, on=True: fixtures.unit_toml(name, [
            {'source': script, 'dest': f'/usr/local/libexec/{name}', 'mode': '0755'},
            {'source': source(f'com.test.{name}.plist', fixtures.job_plist(f'com.test.{name}', ['/bin/sh', f'/usr/local/libexec/{name}']).decode()),
             'dest': f'/Library/LaunchDaemons/com.test.{name}.plist', 'mode': '0644'}], default_on=on)
        self.text = (fixtures.BASE + 'addons = ["addon"]\n' + unit('one') + unit('two', False) +
                     fixtures.unit_toml('cli', [{'source': script, 'dest': '/usr/local/bin/cli', 'mode': '0755'}]))
        self.manifest = fixtures.write(self.tmp / 'userland.toml', self.text)
        self.trust = fixtures.write(self.tmp / 'trust', fixtures.trust_cache([[b'\x22' * 20]]))
        self.installed = self.tmp / 'installed'
        row = {'unit': 'addon', 'dest': '/usr/local/libexec/addon', 'name': 'addon', 'kind': 'file', 'owner': 'root:wheel', 'mode': '0755',
               'on': True, 'sha256': stage.sha(DATA)}
        stage.sync_tree(self.installed, stage.staging_tree({}, [(row, DATA)]))

    def build(self, name, carry, *args, refused=''):
        output = io.StringIO()
        argv = ['stage.py', '--manifest', self.manifest, '--installed-trust', self.trust, '--live', self.tmp / name / 'live',
                '--carry', carry, *args]
        with patch.object(sys, 'argv', [str(a) for a in argv]), patch.dict(os.environ, PIANO_NPU_RUNTIME='off'), \
                contextlib.redirect_stdout(output):
            if refused:
                with self.assertRaisesRegex(SystemExit, refused):
                    stage.main()
                return None
            stage.main()
        self.output = output.getvalue()
        return self.tmp / name / 'live/staging'

    def units(self, staging):
        rows, _ = stage.read_staging(staging)
        return {r[0]: r[2] for r in sorted(rows, key=lambda r: r[1] == 'file')[::-1]}

    def test_choices_hold_until_the_command_line_changes_them(self):
        a = self.build('a', self.installed, '--off', 'one', '--on', 'two', '--exclude', 'cli', '--drop', 'addon')
        self.assertEqual(self.units(a), {'one': '0', 'two': '1'})
        b = self.build('b', a)
        self.assertEqual(self.units(b), {'one': '0', 'two': '1'})
        self.assertIn('one: off, as chosen for the installed staging', self.output)
        self.assertEqual((self.tmp / 'a/live/userland-update.tar').read_bytes(), (self.tmp / 'b/live/userland-update.tar').read_bytes())
        c = self.build('c', b, '--on', 'one', '--on', 'cli', '--off', 'two')
        self.assertEqual(self.units(c), {'one': '1', 'two': '0', 'cli': '1'})
        d = self.build('d', c)
        self.assertEqual(self.units(d), {'one': '1', 'two': '0', 'cli': '1'})
        plist = (d / 'files/one/com.test.one.plist').read_bytes()
        self.assertNotIn(b'Disabled', plist)

    def test_an_addon_can_be_left_out_again(self):
        a = self.build('a', self.installed, '--drop', 'addon')
        self.assertIn('dropped addon', self.output)
        self.build('b', a, '--drop', 'addon')
        report = json.loads((self.tmp / 'b/live/live.json').read_text())
        self.assertEqual(report['carry']['dropped'], [])
        self.build('c', a)
        lost = self.tmp / 'lost'   # without a recorded choice a missing addon still stops the build, and a wrong name too
        stage.sync_tree(lost, stage.staging_tree({}, []))
        self.build('d', lost, refused='addon addon: not installed')
        self.build('e', a, '--drop', 'nosuch', refused='--drop nosuch: not installed')

    def test_a_choice_ends_with_its_unit_and_no_choice_is_invented(self):
        a = self.build('a', self.installed, '--off', 'one', '--exclude', 'cli')
        self.manifest.write_text(self.text.replace('name = "one"', 'name = "uno"').replace('name = "cli"', 'name = "cmd"'))
        b = self.build('b', a, '--drop', 'one')
        self.assertEqual(self.units(b), {'uno': '1', 'two': '0', 'cmd': '1', 'addon': '1'})
        self.assertNotIn(b'# choice', (b / 'manifest.tsv').read_bytes())
        # an installed staging from before choices were recorded: the plan decides, and says so
        rows = [line for line in (a / 'manifest.tsv').read_text().splitlines(keepends=True) if not line.startswith('# choice')]
        tree = {p.relative_to(a).as_posix(): (p.read_bytes(), p.stat().st_mode & 0o777) for p in a.rglob('*') if p.is_file()}
        tree['manifest.tsv'] = (''.join(rows).encode(), 0o644)
        del tree['SHA256SUMS']
        tree['SHA256SUMS'] = (''.join(f'{stage.sha(d)}  {n}\n' for n, (d, _) in sorted(tree.items())).encode(), 0o644)
        stage.sync_tree(self.tmp / 'before', tree)
        self.manifest.write_text(self.text)
        c = self.build('c', self.tmp / 'before')
        self.assertEqual(self.units(c)['one'], '1')
        self.assertIn('one: off in the installed staging with no recorded choice', self.output)

    def test_the_installer_reads_a_manifest_with_choices(self):
        a = self.build('a', self.installed, '--off', 'one', '--drop', 'addon')
        self.assertIn(b'# choice\toff\tone\n', (a / 'manifest.tsv').read_bytes())
        rig = self.rig()
        stage.sync_tree(rig.tmp / 'stage', {p.relative_to(a).as_posix(): (p.read_bytes(), p.stat().st_mode & 0o777)
                                           for p in a.rglob('*') if p.is_file()})
        for mode in ('--live', '--check'):
            code, output = rig.run(mode)
            self.assertEqual(code, 0, output)
        self.assertEqual(rig.loaded(), set())

    def test_a_cut_run_leaves_no_receipt(self):
        self.build('a', self.installed)
        live = self.tmp / 'a/live'
        real = Path.replace
        for victim in ('userland-update.tar', 'apply-update.sh', 'live.json'):
            def cut(path, target, victim=victim):
                if Path(path).name == victim:
                    raise KeyboardInterrupt
                return real(path, target)
            with patch.object(Path, 'replace', cut), self.assertRaises(KeyboardInterrupt):
                self.build('a', self.installed, '--off', 'one')
            self.assertFalse((live / 'live.json').exists(), victim)
            self.build('a', self.installed)
            report = json.loads((live / 'live.json').read_text())
            self.assertEqual(report['archive_sha256'], stage.sha((live / 'userland-update.tar').read_bytes()))


if __name__ == '__main__':
    unittest.main()
