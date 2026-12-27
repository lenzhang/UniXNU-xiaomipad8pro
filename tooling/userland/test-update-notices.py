#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests for piano-update-notices: new and installed preference stores, and the agent's override per account.

The launchctl stand-in and the account cases follow yzddmr6/onepluspad-2pro-macos tests/image/test_project_links.py at
8ba1bacd308cd8c9f370867ffa0f331450a854c4. defaults and PlistBuddy are the real ones, on scratch files. Nothing here talks to launchd.
Run after composing configs/userland.toml and startup-jobs/tasks.h: Connected runs the program from its row and its unit."""
import importlib.util
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SCRIPT = HERE / 'piano-update-notices.sh'
PROGRAM = '/usr/local/libexec/piano-update-notices'
LABEL = 'com.unixnu.piano-update-notices'
AGENT = 'com.apple.SoftwareUpdateNotificationManager'
UPDATES = {'AutomaticDownload': False, 'AutomaticallyInstallMacOSUpdates': False}
SECURITY = {'ConfigDataInstall': True, 'CriticalUpdateInstall': True}
STOCK = dict.fromkeys([*UPDATES, *SECURITY], True)   # what a stock Mac has

# launchd: a domain is there when $STATE/domains names it, an agent is loaded when $STATE/loaded does, and $STATE/overrides.UID holds
# an account's list, which gui/UID and user/UID share.
LAUNCHCTL = r'''#!/bin/sh
printf '%s\n' "$*" >> "$STATE/calls"
domain=$(printf '%s\n' "$2" | cut -d/ -f1,2); uid=${domain#*/}
grep -qxF "$domain" "$STATE/domains" || { echo "Could not find domain for $domain" >&2; exit 113; }
case $1 in
print) [ "$2" = "$domain" ] || grep -qxF "$2" "$STATE/loaded" || exit 113 ;;
print-disabled)
    [ ! -e "$STATE/unreadable" ] || exit 5
    printf '\n\tdisabled services = {\n'; cat "$STATE/overrides.$uid" 2>/dev/null; printf '\t}\n' ;;
disable) printf '\t\t"%s" => disabled\n' "${2##*/}" >> "$STATE/overrides.$uid" ;;
bootout) [ ! -e "$STATE/protected" ] || exit 150; grep -vxF "$2" "$STATE/loaded" > "$STATE/new"; mv "$STATE/new" "$STATE/loaded" ;;
*) exit 64 ;;
esac
'''


class Tablet:
    """A scratch Data store, and one boot's run of the program on it."""

    def __init__(self, test, uids=(), prefs=None):
        # cfprefsd writes to /tmp even where the per-user temporary directory is closed to it.
        temp = tempfile.TemporaryDirectory(prefix='update-notices-', dir='/tmp')
        test.addCleanup(temp.cleanup)
        self.test, self.tmp = test, Path(temp.name).resolve()
        for name in ('prefs', 'db', 'kit', 'state', 'bin', 'Users'):
            (self.tmp / name).mkdir()
        for name in ('calls', 'domains', 'loaded', 'log'):
            (self.tmp / 'state' / name).write_text('')
        for uid in (0, *uids):   # /Users/Shared is root's
            (self.tmp / 'Users' / str(uid)).mkdir()
        self.tool('launchctl', LAUNCHCTL)
        self.tool('logger', '#!/bin/sh\nshift 2; printf \'%s\\n\' "$*" >> "$STATE/log"\n')
        self.prefs = self.tmp / 'prefs/com.apple.SoftwareUpdate.plist'
        if prefs is not None:
            self.prefs.write_bytes(plistlib.dumps(prefs))

    def tool(self, name, text):
        path = self.tmp / 'bin' / name
        path.write_text(text)
        path.chmod(0o755)

    def state(self, name, *lines):
        (self.tmp / 'state' / name).write_text(''.join(f'{line}\n' for line in lines))

    def program(self):
        """The shipped script with this store's paths and stand-ins for launchd and the log."""
        text = SCRIPT.read_text()
        for old, new in [('/bin/launchctl', f'{self.tmp}/bin/launchctl'), ('/usr/bin/logger', f'{self.tmp}/bin/logger'),
                         ('/Library/Preferences/com.apple.SoftwareUpdate', f'{self.tmp}/prefs/com.apple.SoftwareUpdate'),
                         ('/private/var/db/com.apple.xpc.launchd', f'{self.tmp}/db'),
                         ('/private/var/db/piano-userland', f'{self.tmp}/kit'),
                         ('/Users/*', f'{self.tmp}/Users/*'), ('/usr/bin/stat -f %u', 'basename')]:
            self.test.assertIn(old, text)
            text = text.replace(old, new)
        return text

    def boot(self, want=0):
        self.state('calls')
        self.state('log')
        done = subprocess.run(['/bin/sh', '-c', self.program()], capture_output=True, text=True, timeout=60,
                              env={'PATH': '/usr/bin:/bin', 'STATE': str(self.tmp / 'state')})
        self.test.assertEqual(done.returncode, want, done.stdout + done.stderr)
        return self.changes()

    def changes(self):
        """What a run asked launchd to change."""
        calls = (self.tmp / 'state/calls').read_text().splitlines()
        return [call for call in calls if call.split()[0] not in ('print', 'print-disabled')]

    def log(self):
        return (self.tmp / 'state/log').read_text()

    def values(self):
        return plistlib.loads(self.prefs.read_bytes())

    def files(self):
        return {int(f.name.split('.')[1]): plistlib.loads(f.read_bytes()) for f in (self.tmp / 'db').glob('disabled.*.plist')}


class Settings(unittest.TestCase):
    def test_a_new_store(self):
        tablet = Tablet(self)
        tablet.boot()
        self.assertEqual(tablet.values(), UPDATES | SECURITY)

    def test_an_installed_store_downloads_no_macos_update_and_keeps_its_other_keys(self):
        other = {'LastResultCode': 2, 'RecommendedUpdates': [{'Identifier': 'example'}], 'AutomaticCheckEnabled': True}
        tablet = Tablet(self, prefs=STOCK | other)
        tablet.boot()
        self.assertEqual(tablet.values(), UPDATES | SECURITY | other)

    def test_security_data_somebody_turned_off_stays_off(self):
        tablet = Tablet(self, prefs={'ConfigDataInstall': False})
        tablet.boot()
        self.assertEqual(tablet.values(), UPDATES | SECURITY | {'ConfigDataInstall': False})

    def test_app_updates_are_not_touched(self):
        tablet = Tablet(self, prefs=STOCK)
        apps = {name: plistlib.dumps({'AutoUpdate': True, 'AutomaticDownload': True, 'other': name})
                for name in ('com.apple.commerce', 'com.apple.appstored', 'com.unixnu.piano')}
        for name, data in apps.items():
            (tablet.tmp / f'prefs/{name}.plist').write_bytes(data)
        tablet.boot()
        for name, data in apps.items():
            self.assertEqual((tablet.tmp / f'prefs/{name}.plist').read_bytes(), data)
        self.assertCountEqual([f.name for f in (tablet.tmp / 'prefs').iterdir()],
                              ['com.apple.SoftwareUpdate.plist', *(f'{name}.plist' for name in apps)])

    def test_a_later_choice_in_system_settings_stands(self):
        tablet = Tablet(self, prefs=STOCK)
        tablet.boot()
        subprocess.run(['/usr/bin/defaults', 'write', str(tablet.prefs.with_suffix('')), 'AutomaticDownload', '-bool', 'true'],
                       check=True, timeout=30)
        tablet.boot()
        self.assertEqual(tablet.values(), UPDATES | SECURITY | {'AutomaticDownload': True})

    def test_a_failed_write_is_made_up_for(self):
        tablet = Tablet(self, uids=[501], prefs=STOCK)
        tablet.tool('defaults', '#!/bin/sh\nexit 1\n')
        real, stub = tablet.program, f'{tablet.tmp}/bin/defaults'
        tablet.program = lambda: real().replace('/usr/bin/defaults', stub)
        tablet.boot(want=1)
        self.assertEqual(tablet.files(), {501: {AGENT: True}})   # the notices are off all the same
        tablet.program = real
        tablet.boot()
        self.assertEqual(tablet.values(), UPDATES | SECURITY)


class Notices(unittest.TestCase):
    def test_accounts_without_a_session(self):
        # At boot no account is logged in: launchd reads disabled.<uid>.plist when it creates the session.
        tablet = Tablet(self, uids=[501, 502])
        (tablet.tmp / 'db/disabled.501.plist').write_bytes(plistlib.dumps({'b.agent': False, 'user.choice': True}))
        self.assertEqual(tablet.boot(), [])
        self.assertEqual(tablet.files(), {501: {AGENT: True, 'b.agent': False, 'user.choice': True}, 502: {AGENT: True}})

    def test_a_written_account_is_left_alone(self):
        tablet = Tablet(self, uids=[501])
        tablet.boot()
        file = tablet.tmp / 'db/disabled.501.plist'
        before = file.read_bytes(), file.stat().st_mtime_ns, file.stat().st_ino
        self.assertEqual((tablet.boot(), tablet.log()), ([], ''))
        self.assertEqual((file.read_bytes(), file.stat().st_mtime_ns, file.stat().st_ino), before)

    def test_a_session_that_was_there_first_loses_the_agent_at_once(self):
        tablet = Tablet(self, uids=[501, 502])
        tablet.state('domains', 'gui/501', 'user/501')
        tablet.state('loaded', f'gui/501/{AGENT}', 'gui/501/com.apple.usernoted')
        self.assertEqual(tablet.boot(), [f'disable gui/501/{AGENT}', f'bootout gui/501/{AGENT}'])
        self.assertEqual((tablet.tmp / 'state/loaded').read_text(), 'gui/501/com.apple.usernoted\n')
        self.assertEqual(tablet.files(), {502: {AGENT: True}})
        self.assertEqual(tablet.boot(), [])

    def test_an_account_whose_background_domain_is_there(self):
        # launchd has read the file already, so only launchctl changes what the login will use.
        tablet = Tablet(self, uids=[501])
        tablet.state('domains', 'user/501')
        self.assertEqual(tablet.boot(), [f'disable user/501/{AGENT}'])
        self.assertEqual(tablet.files(), {})

    def test_an_agent_somebody_enabled_stays(self):
        tablet = Tablet(self, uids=[501, 502])
        tablet.state('domains', 'gui/501')
        tablet.state('loaded', f'gui/501/{AGENT}')
        tablet.state('overrides.501', f'\t\t"{AGENT}" => enabled')
        (tablet.tmp / 'db/disabled.502.plist').write_bytes(plistlib.dumps({AGENT: False}))
        self.assertEqual(tablet.boot(), [])
        self.assertEqual(tablet.files(), {502: {AGENT: False}})

    def test_a_refused_bootout_waits_for_the_next_login(self):
        tablet = Tablet(self, uids=[501])
        tablet.state('domains', 'gui/501')
        tablet.state('loaded', f'gui/501/{AGENT}')
        tablet.state('protected')
        self.assertEqual(tablet.boot(), [f'disable gui/501/{AGENT}', f'bootout gui/501/{AGENT}'])
        self.assertIn('until the next login', tablet.log())

    def test_an_unreadable_answer_changes_nothing_and_is_tried_again(self):
        tablet = Tablet(self, uids=[501, 502])
        tablet.state('domains', 'gui/501')
        tablet.state('unreadable')
        self.assertEqual(tablet.boot(want=1), [])
        self.assertEqual(tablet.files(), {502: {AGENT: True}})   # the other account is served

    def test_only_the_agent_goes(self):
        # softwareupdated fetches XProtect's data; the App Store's agents update apps.
        labels = re.findall(r'com\.apple\.[A-Za-z.]+', re.sub(r'^\s*#.*', '', SCRIPT.read_text(), flags=re.M))
        self.assertCountEqual(set(labels), {AGENT, 'com.apple.SoftwareUpdate', 'com.apple.xpc.launchd'})


class Connected(unittest.TestCase):
    def test_piano_helper_starts_it_once_per_boot(self):
        """The real PianoHelper with the shipped row, run on an installed store."""
        rows = re.findall(r'^    \{ \.scope.*? \},\n', (HERE / 'startup-jobs/tasks.h').read_text(), re.M | re.S)
        mine = [row for row in rows if f'"{LABEL}"' in row]
        self.assertEqual(len(mine), 1, 'no row in startup-jobs/tasks.h')
        self.assertIn('.scope = SYSTEM', mine[0])
        self.assertIn('AT_LOAD | ONLY_ONCE', mine[0])
        tablet = Tablet(self, uids=[501], prefs=STOCK)
        source = tablet.tmp / 'helper'
        shutil.copytree(HERE / 'startup-jobs', source)
        tablet.tool('piano-update-notices', tablet.program())
        # Its row as it ships, but in the session scope, whose helper needs no root.
        row = mine[0].replace(PROGRAM, f'{tablet.tmp}/bin/piano-update-notices').replace('.scope = SYSTEM', '.scope = AQUA')
        (source / 'tasks.h').write_text(f'static const struct Task tasks[] = {{\n{row}}};\n')
        code = (source / 'PianoHelper.c').read_text()
        for old, new in [('"/Library/Preferences/com.unixnu.piano.startup-disabled"', json.dumps(f'{tablet.tmp}/off')),
                         ('"/Library/Preferences/com.unixnu.piano.startup-migrated"', json.dumps(f'{tablet.tmp}/migrated')),
                         ('    if (mkdir(directory, 0700)',
                          f'    strlcpy(directory, "{tablet.tmp}/session", sizeof(directory));\n    if (mkdir(directory, 0700)')]:
            self.assertEqual(code.count(old), 1)
            code = code.replace(old, new)
        (source / 'PianoHelper.c').write_text(code)
        helper = tablet.tmp / 'PianoHelper'
        subprocess.run(['xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2', str(source / 'PianoHelper.c'), '-o', str(helper)],
                       check=True, timeout=60)
        finished = tablet.tmp / 'session' / LABEL
        for log in ('disabled for uid 501', ''):   # the second helper of the same boot has nothing to do
            tablet.state('log')
            with subprocess.Popen([helper, 'session'], env={'PATH': '/usr/bin:/bin', 'STATE': str(tablet.tmp / 'state')}) as proc:
                try:
                    if log:
                        for _ in range(400):
                            if finished.exists() and finished.stat().st_size:
                                break
                            self.assertIsNone(proc.poll())
                            subprocess.run(['/bin/sleep', '0.05'], check=True)
                    else:
                        subprocess.run(['/bin/sleep', '0.5'], check=True)
                finally:
                    proc.terminate()
                    self.assertEqual(proc.wait(timeout=20), 0)
            self.assertIn(log, tablet.log()) if log else self.assertEqual(tablet.log(), '')
        self.assertEqual(tablet.values(), UPDATES | SECURITY)
        self.assertEqual(tablet.files(), {501: {AGENT: True}})

    def test_the_kit_installs_it_by_default(self):
        spec = importlib.util.spec_from_file_location('test_stage', HERE / 'test-stage.py')
        fixtures = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixtures)
        stage = fixtures.stage
        plan = stage.load_manifest(ROOT / 'configs/userland.toml')
        plan = dict(plan, units=[unit for unit in plan['units'] if unit['name'] == SCRIPT.stem])
        self.assertEqual([(unit['on'], unit['default_on'], unit['planned']) for unit in plan['units']], [(True, True, False)])
        with tempfile.TemporaryDirectory(prefix='update-notices-kit-') as tmp:
            rig = fixtures.Rig(Path(tmp), '/bin/sh')
            stage.sync_tree(rig.tmp / 'stage', stage.staging_tree(plan, stage.build_all(plan, rig.tmp / 'build')))
            for mode in ('--boot', '--live', '--check'):   # the seed's first boot, an update, its check
                code, out = rig.run(mode)
                self.assertEqual(code, 0, out)
                installed = rig.root(PROGRAM)
                self.assertEqual((installed.read_bytes(), installed.stat().st_mode & 0o777), (SCRIPT.read_bytes(), 0o755))


if __name__ == '__main__':
    unittest.main()
