#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise preparation of a mixed legacy and bundled release on the host."""
import plistlib
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from prepare import prepare, stage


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
        archived_agents = app / 'Contents/Library/LaunchAgents'
        for old_agent in (monitor / 'LaunchAgents').glob('*.plist'):
            shutil.copyfile(old_agent, archived_agents / old_agent.name)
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
        daemon = '/Library/LaunchDaemons/com.unixnu.piano-fixture.plist'
        helper = '/usr/local/libexec/piano-fixture'
        add(helper, b'#!/bin/sh\nexit 0\n', mode='0755')
        add(daemon, plistlib.dumps({'Label': 'com.unixnu.piano-fixture', 'ProgramArguments': ['/bin/sh', helper]}))
        before = tmp / 'before'
        stage.sync_tree(before, stage.staging_tree({}, staged))

        trust = tmp / 'installed.trustcache'
        trust.write_bytes(bytes(4))
        prepare(before, tmp / 'prepared', trust)
        rows, files = stage.read_staging(tmp / 'prepared/staging')
        by_dest = {r[8]: r for r in rows}
        self.assertNotIn(legacy, by_dest)
        self.assertNotIn(stage.AGENT_DIR + coreimage + '.plist', by_dest)   # the Core Image apply agent has no job any more
        # Piano Monitor's two embedded agents stay in its seal as inert resources; no other agent is embedded.
        self.assertEqual({Path(r[8]).stem for r in rows if stage.BUNDLED_AGENT.fullmatch(r[8])},
                         {'com.unixnu.piano-osk-watch', 'com.unixnu.piano-passd-policy'})
        self.assertEqual(files[by_dest[stage.MONITOR][7]], (app / 'Contents/MacOS/PianoMonitor').read_bytes())
        view = '/private/var/ngpu/app-library/'
        self.assertEqual(by_dest[view + 'LaunchDaemons/com.unixnu.piano-first-login.plist'][1:3], ['file', '1'])
        self.assertEqual(by_dest[daemon][1], 'daemon')
        self.assertEqual(plistlib.loads(files[by_dest[daemon][7]])['ProgramArguments'], [helper])
        for name in ('osk-watch', 'rotated'):
            row = by_dest[f'{view}LaunchAgents/com.unixnu.piano-{name}-loginwindow.plist']
            self.assertEqual(row[1:3], ['file', '1'])
            job = plistlib.loads(files[row[7]])
            self.assertEqual(job['LimitLoadToSessionType'], 'LoginWindow')
            self.assertNotIn('AssociatedBundleIdentifiers', job)
        # Nothing of ours under /Library's launchd directories but the fixture's own historical daemon.
        self.assertEqual([d for d in by_dest if d.startswith(('/Library/LaunchAgents/', '/Library/LaunchDaemons/'))], [daemon])

if __name__ == '__main__':
    unittest.main()
