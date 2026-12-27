#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""piano-desktop-ux.sh against a launchctl made of a JSON file: what was disabled stays disabled, everything else loads. No launchd."""
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(sys.argv.pop(1)).resolve()
SYSTEM = {'com.apple.GameController.gamecontrollerd': 'com.apple.GameController.gamecontrollerd'}
GUI = {'com.apple.GamePolicyAgent': 'com.apple.GamePolicyAgent', 'com.apple.WindowManager.agent': 'com.apple.WindowManager',
       'com.apple.usernoted': 'com.apple.usernoted', 'com.apple.chronod': 'com.apple.chronod'}
# As launchd does: a disabled job does not bootstrap, and the disabled list prints every override, on or off.
LAUNCHCTL = f'''#!{sys.executable}
import json, os, sys
path = os.environ['STORE']
store = json.load(open(path))
verb, target, *rest = sys.argv[1:]
store['calls'].append(' '.join(sys.argv[1:]))
domain, label = (target, '') if target.count('/') == target.startswith('gui') else target.rsplit('/', 1)
code, here = 0, store['domains'].get(domain)
if here is None:
    code = 125
elif verb == 'print':
    code = 0 if not label or label in here['loaded'] else 113
elif verb == 'print-disabled':
    if store.get('mute'): code = 1
    else: print('\\n\\tdisabled services = {{\\n' + ''.join(f'\\t\\t"{{k}}" => {{v}}\\n' for k, v in here['override'].items()) + '\\t}}')
elif verb == 'enable': here['override'][label] = 'enabled'
elif verb == 'bootstrap':
    label = open(rest[0]).read()
    if here['override'].get(label) == 'disabled': code = 119
    else: here['loaded'].append(label)
else: code = 64
json.dump(store, open(path, 'w'))
sys.exit(code)
'''


class DesktopUx(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix='desktop4-ux-')
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        for kind, jobs in (('LaunchDaemons', SYSTEM), ('LaunchAgents', GUI)):
            folder = self.root / 'root/System/Library' / kind
            folder.mkdir(parents=True)
            for label, stem in jobs.items():
                (folder / f'{stem}.plist').write_text(label)
        (self.root / 'bin').mkdir()
        for name, text in (('launchctl', LAUNCHCTL), ('logger', '#!/bin/sh\n')):
            (self.root / 'bin' / name).write_text(text)
            (self.root / 'bin' / name).chmod(0o755)
        self.boot()

    def boot(self, system=None, gui=None, session=True, **extra):
        domains = {'system': {'loaded': [], 'override': system or {}}}
        if session:
            domains['gui/501'] = {'loaded': [], 'override': gui or {}}
        (self.root / 'store').write_text(json.dumps({'domains': domains, 'calls': [], **extra}))

    def run_unit(self, *args):
        env = {'PATH': f'{self.root}/bin:/usr/bin:/bin', 'PIANO_USERLAND_ROOT': str(self.root / 'root'), 'STORE': str(self.root / 'store')}
        done = subprocess.run(['/bin/sh', str(SCRIPT), *args], env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.store = json.loads((self.root / 'store').read_text())
        return done.stdout

    def loaded(self, domain):
        return set(self.store['domains'][domain]['loaded'])

    def test_no_choice(self):
        self.run_unit()
        self.assertEqual((self.loaded('system'), self.loaded('gui/501')), (set(SYSTEM), set(GUI)))
        self.run_unit()
        self.assertEqual(sum(c.startswith('bootstrap') for c in self.store['calls']), 5)   # the second boot run changes nothing
        self.assertEqual(self.store['domains']['gui/501']['override'], {})

    def test_disabled_stays_disabled(self):
        self.boot({next(iter(SYSTEM)): 'disabled'}, {'com.apple.chronod': 'disabled', 'com.apple.WindowManager.agent': 'disabled'})
        for _ in range(2):   # this boot and the next
            self.run_unit()
            self.assertEqual(self.store['domains']['system']['override'], {next(iter(SYSTEM)): 'disabled'})
            self.assertEqual(self.store['domains']['gui/501']['override'],
                             {'com.apple.chronod': 'disabled', 'com.apple.WindowManager.agent': 'disabled'})
            self.assertEqual((self.loaded('system'), self.loaded('gui/501')), (set(), {'com.apple.GamePolicyAgent', 'com.apple.usernoted'}))
        self.assertIn('com.apple.chronod disabled (gui/501)', self.run_unit('--status'))
        log = (self.root / 'root/private/var/db/piano-userland/desktop-ux/log').read_text()
        self.assertIn('com.apple.chronod: disabled in gui/501; left as it is', log)

    def test_upgrade(self):
        """The old unit left "enabled" overrides behind: they change nothing, and a later choice counts."""
        self.boot({k: 'enabled' for k in SYSTEM}, {k: 'enabled' for k in GUI} | {'com.apple.usernoted': 'disabled'})
        self.run_unit()
        self.assertEqual(self.loaded('gui/501'), set(GUI) - {'com.apple.usernoted'})
        self.assertEqual(self.loaded('system'), set(SYSTEM))

    def test_no_answer(self):
        """The disabled list cannot be read: launchd still refuses the disabled job, and nothing is switched on."""
        self.boot(gui={'com.apple.chronod': 'disabled'}, mute=True)
        self.run_unit()
        self.assertEqual(self.store['domains']['gui/501']['override'], {'com.apple.chronod': 'disabled'})
        self.assertEqual(self.loaded('gui/501'), set(GUI) - {'com.apple.chronod'})

    def test_no_session_and_switch(self):
        self.boot(session=False)
        self.run_unit()
        self.assertEqual(self.loaded('system'), set(SYSTEM))
        self.assertFalse([c for c in self.store['calls'] if not c.startswith(('print', 'bootstrap system'))])
        (self.root / 'root/private/var/db/piano-userland/desktop-ux/off').touch()
        self.boot()
        self.run_unit()
        self.assertEqual(self.store['calls'], [])


if __name__ == '__main__':
    unittest.main()
