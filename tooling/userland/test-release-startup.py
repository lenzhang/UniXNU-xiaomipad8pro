#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise checksum-bound startup retirement selections on scratch roots."""

import importlib.util
from pathlib import Path
import plistlib
import subprocess
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('startup_release_fixtures', Path(__file__).with_name('test-stage.py'))
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)
stage = fixtures.stage
MONITOR = '/Applications/PianoMonitor.app'
AGENTS = MONITOR + '/Contents/Library/LaunchAgents'
CATALOG = '/usr/local/libexec/piano-startup-retired.tsv'
CHOICES = '/Library/Preferences/com.unixnu.piano.startup-migrated'


class ReleaseStartup(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='release-startup-')
        self.addCleanup(temp.cleanup)
        self.tmp = Path(temp.name)
        self.rig = fixtures.Rig(self.tmp, '/bin/sh')
        self.launchd = self.tmp / 'launchd'
        (self.launchd / 'loaded').write_text('gui/0\ngui/501\n')
        launchctl = self.tmp / 'bin/launchctl'
        ctl = launchctl.read_text().replace('  print) grep -qxF "$2" "$L/loaded" || exit 113 ;;', '''
  asuser) cat "$L/status.$2" ;;
  print) grep -qxF "$2" "$L/loaded" || exit 113
    if [ -f "$L/paths/$2" ]; then printf '\\tpath = %s\\n' "$(cat "$L/paths/$2")"; fi ;;''')
        ctl = ctl.replace('    echo "$2/$label" >> "$L/loaded" ;;', '''
    mkdir -p "$L/paths/$2"
    printf '%s\\n' "${3#"$PIANO_USERLAND_ROOT"}" > "$L/paths/$2/$label"
    echo "$2/$label" >> "$L/loaded" ;;''')
        launchctl.write_text(ctl)
        self.support = fixtures.build_c(self.tmp / 'build', 'PianoSupport', '''
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "sync-volume")) return 0;
    if (argc == 4 && !strcmp(argv[1], "exchange")) return renamex_np(argv[2], argv[3], RENAME_SWAP) != 0;
    return 1;
}
''').read_bytes()

    def monitor(self, version, labels=()):
        app = self.tmp / version / 'PianoMonitor.app'
        fixtures.write(app / 'Contents/MacOS/PianoMonitor', self.support, 0o755)
        fixtures.write(app / 'Contents/Info.plist', plistlib.dumps({
            'CFBundleIdentifier': 'com.unixnu.piano-monitor', 'CFBundleExecutable': 'PianoMonitor',
            'CFBundlePackageType': 'APPL', 'CFBundleVersion': version,
        }))
        for label in labels:
            fixtures.write(app / f'Contents/Library/LaunchAgents/{label}.plist',
                           fixtures.job_plist(label, ['/usr/bin/true'], LimitLoadToSessionType='Aqua'))
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', app],
                       check=True, capture_output=True, timeout=30)
        return ('piano-monitor-app', True,
                [(f'{MONITOR}/{p.relative_to(app)}', f'{p.stat().st_mode & 0o777:04o}', p.read_bytes())
                 for p in sorted(app.rglob('*')) if p.is_file()])

    def successor(self, units, retirements):
        catalog = ''.join(f'{scope}\t{label}\n' for scope, label in
                          dict.fromkeys((scope, label) for scope, label, _ in retirements)).encode()
        tree = self.rig.files([*units, ('piano-support', True, [
            (CATALOG, '0644', catalog),
            ('/usr/local/libexec/PianoSupport', '0755', self.support),
        ])])
        name = 'release-startup-retirements.tsv'
        data = ''.join(f'{scope}\t{label}\t{dest}\n' for scope, label, dest in retirements).encode()
        tree[name] = (data, 0o644)
        sums, mode = tree['SHA256SUMS']
        tree['SHA256SUMS'] = (sums + f'{stage.sha(data)}  {name}\n'.encode(), mode)
        stage.sync_tree(self.tmp / 'stage', tree)
        return tree

    def install(self):
        rc, log = self.rig.run('--live')
        self.assertEqual(rc, 0, log)

    def test_embedded_only_release_captures_aqua_approval_and_disable(self):
        pending = 'com.unixnu.piano-camera-default'
        unregistered = 'com.unixnu.piano-aerial-idle-still'
        disabled = 'com.unixnu.piano-rotated'
        labels = (pending, unregistered, disabled)
        (self.launchd / 'status.501').write_text(
            f'{pending}.plist status=2\n{unregistered}.plist status=0\n{disabled}.plist status=1\n')
        (self.launchd / 'disabled').write_text(f'gui/501/{disabled}\n')
        self.rig.files([self.monitor('1', labels)])
        self.install()
        self.successor([self.monitor('2')], [('aqua', label, f'{AGENTS}/{label}.plist') for label in labels])
        self.install()

        self.assertCountEqual(self.rig.root(CHOICES).read_text().splitlines(), [
            f'gui/501 {pending} pending', f'gui/501 {unregistered} unregistered', f'gui/501 {disabled} disabled',
        ])

    def test_retirement_stops_only_loaded_paths_selected_by_release(self):
        retained = 'com.unixnu.piano-rotated'
        retired = 'com.unixnu.piano-aerial-idle-still'
        self.rig.files([self.monitor('1', (retained, retired))])
        self.install()
        loaded = {}
        for label in (retained, retired):
            path = f'/Library/LaunchAgents/{label}.plist'
            fixtures.write(self.rig.root(path), fixtures.job_plist(label, ['/usr/bin/true']))
            job = f'gui/501/{label}'
            fixtures.write(self.launchd / 'paths' / job, path + '\n')
            loaded[job] = path
        with (self.launchd / 'loaded').open('a') as stream:
            stream.writelines(job + '\n' for job in loaded)
        (self.launchd / 'status.501').write_text(f'{retained}.plist status=0\n{retired}.plist status=0\n')
        self.successor([self.monitor('2')], [
            ('aqua', retained, f'{AGENTS}/{retained}.plist'),
            ('aqua', retired, f'{AGENTS}/{retired}.plist'),
            ('aqua', retired, loaded[f'gui/501/{retired}']),
        ])
        self.install()

        self.assertIn(f'gui/501/{retained}', self.rig.loaded())
        self.assertTrue(self.rig.root(loaded[f'gui/501/{retained}']).is_file())
        self.assertNotIn(f'gui/501/{retired}', self.rig.loaded())
        self.assertFalse(self.rig.root(loaded[f'gui/501/{retired}']).exists())


if __name__ == '__main__':
    unittest.main()
