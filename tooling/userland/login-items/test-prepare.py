#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise preparation of a mixed legacy and bundled release on the host."""
import plistlib
from pathlib import Path
import shutil
import os
import subprocess
import tempfile
import unittest

from prepare import prepare, stage

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}


class PrepareOverlay(unittest.TestCase):
    def test_mixed_release_becomes_a_complete_login_layer(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.check_overlay(Path(tmp))

    def check_overlay(self, tmp):
        monitor = stage.D / 'tooling/native/piano-monitor-app'
        subprocess.run(['bash', monitor / 'build-app.sh', tmp], check=True, capture_output=True)
        staged = []

        def add(dest, data, mode='0644'):
            staged.append((dict(unit='pad-install', dest=dest, name=Path(dest).name, kind='file', label='-',
                                staged='files/pad-install' + dest, mode=mode, owner='root:wheel',
                                on=True, sha256=stage.sha(data)), data))

        app = tmp / 'PianoMonitor.app'
        # The installed app of an earlier kit has two agents in its seal.
        archived_agents = app / 'Contents/Library/LaunchAgents'
        archived_agents.mkdir(parents=True)
        rev = ('a0c924bea' if subprocess.run(['git', 'merge-base', '--is-ancestor', 'a0c924bea', 'HEAD'],
                                             env=GIT_ENV, cwd=stage.D, stderr=subprocess.DEVNULL).returncode == 0
               else '6f5d8bb68a88f37145ed5f65ef402e40719177f2')
        for name in ('osk-watch', 'passd-policy'):
            path = f'tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-{name}.plist'
            (archived_agents / Path(path).name).write_bytes(subprocess.check_output(['git', 'show', f'{rev}:' + path],
                                                                                    env=GIT_ENV, cwd=stage.D, timeout=15))
        subprocess.run(['codesign', '--force', '--sign', '-', '-r-', app],
                       input='designated => identifier "com.unixnu.piano-monitor"\n',
                       text=True, check=True, capture_output=True)
        for path in sorted(app.rglob('*')):
            if path.is_file():
                add('/Applications/' + path.relative_to(tmp).as_posix(), path.read_bytes(),
                    mode='0755' if path.name == 'PianoMonitor' else '0644')
        # A partial loose layer plus the complete generic app was a released layout.
        coreimage = 'com.unixnu.piano-coreimage-compat'
        legacy = f'/Library/LaunchAgents/{coreimage}.plist'
        add(legacy, plistlib.dumps({'Label': coreimage, 'Disabled': True,
                                   'ProgramArguments': ['/bin/sh', '/usr/local/bin/piano-coreimage-compat']}))
        daemon = '/Library/LaunchDaemons/com.unixnu.fixture.plist'
        helper = '/usr/local/libexec/piano-fixture'
        add(helper, b'#!/bin/sh\nexit 0\n', mode='0755')
        add(daemon, plistlib.dumps({'Label': 'com.unixnu.fixture', 'ProgramArguments': ['/bin/sh', helper]}))
        pane = '/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet'
        add(pane, b'the retired legacy pane', mode='0755')
        before = tmp / 'before'
        stage.sync_tree(before, stage.staging_tree({}, staged))

        trust = tmp / 'installed.trustcache'
        trust.write_bytes(bytes(4))
        prepare(before, tmp / 'prepared', trust)
        rows, files = stage.read_staging(tmp / 'prepared/staging')
        by_dest = {r[8]: r for r in rows}
        self.assertNotIn(legacy, by_dest)
        self.assertNotIn(pane, by_dest)
        self.assertNotIn(stage.AGENT_DIR + coreimage + '.plist', by_dest)   # the Core Image apply agent has no job any more
        self.assertEqual([r[8] for r in rows if stage.BUNDLED_AGENT.fullmatch(r[8])], [])   # none is left in the app
        fresh = tmp / 'fresh'
        for row in rows:
            if row[8].startswith(stage.MONITOR_APP + '/'):
                path = fresh / row[8].removeprefix('/Applications/')
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(files[row[7]])
        subprocess.run(['codesign', '--verify', '--strict', fresh / 'PianoMonitor.app'], check=True, capture_output=True)
        # The programs of the login layer are files: PianoHelper starts them.
        self.assertEqual(by_dest['/usr/local/libexec/piano-first-login'][1:3], ['file', '1'])
        self.assertEqual(by_dest[daemon][1], 'daemon')
        self.assertEqual(plistlib.loads(files[by_dest[daemon][7]])['ProgramArguments'], [helper])
        # Nothing of ours under /Library's launchd directories but the fixture's own daemon.
        self.assertEqual([d for d in by_dest if d.startswith(('/Library/LaunchAgents/', '/Library/LaunchDaemons/'))], [daemon])

if __name__ == '__main__':
    unittest.main()
