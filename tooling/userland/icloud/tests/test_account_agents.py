#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos tests/image/test_project_links.py (DisabledJobs and its stand-ins) at
# 8ba1bacd308cd8c9f370867ffa0f331450a854c4, adapted for Piano (../NOTICE.md).
"""piano-account-agents.sh and piano-computer-name.sh on a model of launchd and of two accounts, with macOS's own PlistBuddy and
lockf on synthetic files. Everything the scripts name by an absolute path is replaced; nothing outside a temporary folder is used."""
from concurrent.futures import ThreadPoolExecutor
import plistlib
import subprocess
import sys
import tempfile
import time
from pathlib import Path
import unittest

HERE = Path(__file__).resolve().parents[1]
AGENTS, NAME = HERE / 'piano-account-agents.sh', HERE / 'piano-computer-name.sh'
SEED = ['com.apple.bird', 'com.apple.mediastream.mstreamd', 'com.apple.findmy.findmylocateagent',
        'com.apple.findmymacmessenger', 'com.apple.icloud.findmydeviced.findmydevice-user-agent']
PHOTOS = ['com.apple.photolibraryd', 'com.apple.cloudphotod']
JOBS = PHOTOS + SEED

# launchd: domains/<gui|user>.<uid> exists while that domain does; loaded.<uid> lists the session's jobs. Its overrides are the file,
# as launchd writes every change out. fail: a verb and label to refuse once each is asked for; cut: kill the caller at that change.
LAUNCHCTL = r'''#!/bin/sh
printf '%s\n' "$*" >> "$W/calls"
kind=${2%%/*} rest=${2#*/}; uid=${rest%%/*} label=${rest#*/}; [ "$label" != "$rest" ] || label=
[ -e "$W/domains/$kind.$uid" ] || exit 113
grep -qxF "$1 $label" "$W/fail" && exit 5
if grep -qxF "$1 $label" "$W/cut"; then kill -KILL $PPID; exit 9; fi
file=$W/db/disabled.$uid.plist jobs=$W/loaded.$uid
put() { /usr/libexec/PlistBuddy -c "Set :$label $1" "$file" > /dev/null 2>&1 || /usr/libexec/PlistBuddy -c "Add :$label bool $1" "$file" > /dev/null; }
case $1 in
print) [ -z "$label" ] || grep -qxF "$label" "$jobs" || exit 113 ;;
enable) put false ;;
disable) put true ;;
bootout) grep -vxF "$label" "$jobs" > "$jobs.new"; mv "$jobs.new" "$jobs" ;;
bootstrap) label=${3##*/}; label=${label%.plist}
    [ "$(/usr/libexec/PlistBuddy -c "Print :$label" "$file" 2> /dev/null)" != true ] || exit 5
    printf '%s\n' "$label" >> "$jobs" ;;
*) exit 64 ;;
esac
'''


class Tablet:
    def __init__(self, root, shell='/bin/sh', **tables):
        """TABLES: u501={label: disabled} and so on, the accounts and launchd's files for them (None: no file)."""
        self.root, self.shell = Path(root), shell
        for name in ('db', 'domains', 'bin', 'Users/Shared'):
            (self.root / name).mkdir(parents=True)
        for name in ('calls', 'fail', 'cut'):
            (self.root / name).touch()
        for uid, table in tables.items():
            (self.root / 'Users' / uid[1:]).mkdir()
            if table is not None:
                self.write(uid[1:], table)
        self.tool('launchctl', LAUNCHCTL)
        self.tool('stat', '#!/bin/sh\nuid=${3##*/}\n[ "$uid" = Shared ] && uid=0\necho "$uid"\n')
        self.tool('logger', '#!/bin/sh\nshift 2\nprintf "%s\\n" "$*" >> "$W/log"\n')

    def tool(self, name, text):
        (self.root / 'bin' / name).write_text(text)
        (self.root / 'bin' / name).chmod(0o755)

    def path(self, uid):
        return self.root / f'db/disabled.{uid}.plist'

    def write(self, uid, table):
        self.path(uid).write_bytes(plistlib.dumps(table))

    def table(self, uid=501):
        return plistlib.loads(self.path(uid).read_bytes())

    def off(self, uid=501):
        return sorted(label for label, value in self.table(uid).items() if value)

    def program(self, script=AGENTS):
        text = script.read_text()
        for old, new in (('/private/var/db/com.apple.xpc.launchd', self.root / 'db'), ('/private/var/db/piano-userland', self.root / 'state'),
                         ('/Users/*', f'{self.root}/Users/*'), ('/bin/launchctl', self.root / 'bin/launchctl'),
                         ('/usr/bin/stat', self.root / 'bin/stat'), ('/usr/bin/logger', self.root / 'bin/logger')):
            assert old in text, old
            text = text.replace(old, str(new))
        return text

    def command(self, *args):
        return dict(args=[self.shell, '-c', self.program(), 'piano-account-agents', *args], stdin=subprocess.DEVNULL, text=True,
                    env={'PATH': '/usr/bin:/bin', 'W': str(self.root)})

    def boot(self, *args):
        """One run of the boot step; returns its exit status."""
        (self.root / 'calls').write_text('')
        run = subprocess.run(**self.command(*args), capture_output=True, timeout=60)
        self.said = run.stderr
        return run.returncode

    def session(self, uid=501):
        """Somebody logs in: launchd creates the domain and loads every agent that the account's file does not switch off."""
        off = self.off(uid) if self.path(uid).exists() else []
        (self.root / f'loaded.{uid}').write_text(''.join(f'{label}\n' for label in JOBS if label not in off))
        for kind in ('gui', 'user'):
            (self.root / 'domains' / f'{kind}.{uid}').touch()
        return self.loaded(uid)

    def shut_down(self):
        for domain in (self.root / 'domains').iterdir():
            domain.unlink()

    def loaded(self, uid=501):
        return sorted((self.root / f'loaded.{uid}').read_text().split())

    def changes(self):
        return [call for call in (self.root / 'calls').read_text().splitlines() if not call.startswith('print')]

    def record(self, uid=501):
        path = self.root / f'state/account-agents/{uid}'
        return dict(line.split('\t') for line in path.read_text().splitlines()) if path.exists() else None

    def earlier_task(self, uid, *lines):
        folder = self.root / f'Users/{uid}/Library/Application Support/com.unixnu.piano/icloud'
        folder.mkdir(parents=True)
        (folder / 'restored.tsv').write_text(''.join('\t'.join(line) + '\n' for line in lines))


def seeded(photos=True, **more):
    return {**{label: True for label in SEED}, **{label: photos for label in PHOTOS}, **more}


class Checks:
    def tablet(self, **tables):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        return Tablet(folder.name, self.shell, **tables)

    def test_first_login_after_an_upgrade_has_every_agent(self):
        # The second table is a tablet's of 2026-11-22: the photo jobs given back by hand, the rest still off.
        for photos in (True, False):
            t = self.tablet(u501=seeded(photos, **{'com.example.user-choice': True}))
            self.assertEqual(t.boot(), 0)
            self.assertEqual(t.changes(), [])   # nobody is logged in: there is no domain launchctl could change
            self.assertEqual(t.off(), ['com.example.user-choice'])
            self.assertEqual(t.session(), sorted(JOBS))
            self.assertEqual(set(t.record().values()), {'restored'})

    def test_a_new_account_or_store_is_left_alone(self):
        t = self.tablet(u501=None, u502={'com.apple.passd': True})
        self.assertEqual(t.boot(), 0)
        self.assertFalse(t.path(501).exists())
        self.assertEqual((t.table(502), t.record(501), t.record(502)), ({'com.apple.passd': True}, None, None))
        self.assertEqual(t.session(501), sorted(JOBS))

    def test_every_account_by_its_own_table(self):
        t = self.tablet(u501=seeded(), u502={'com.apple.bird': True}, u503=seeded())
        self.assertEqual(t.boot(), 0)
        self.assertEqual([t.off(uid) for uid in (501, 502, 503)], [[], ['com.apple.bird'], []])

    def test_a_choice_of_the_user_before_and_after(self):
        for label in JOBS:
            t = self.tablet(u501={label: True})
            self.assertEqual((t.boot(), t.off(), t.record()), (0, [label], None))
        t = self.tablet(u501=seeded())
        t.boot()
        t.write(501, {**t.table(), 'com.apple.bird': True})
        self.assertEqual((t.boot(), t.off(), t.changes()), (0, ['com.apple.bird'], []))

    def test_a_session_that_is_up_gets_them_too(self):
        t = self.tablet(u501=seeded())
        self.assertEqual(t.session(), [])
        self.assertEqual(t.boot(), 0)
        self.assertEqual((t.off(), t.loaded()), ([], sorted(JOBS)))
        self.assertIn('bootstrap gui/501 /System/Library/LaunchAgents/com.apple.bird.plist', t.changes())
        self.assertEqual((t.boot(), t.changes()), (0, []))

    def test_only_the_user_domain_exists(self):
        # A process of the account runs without a desktop: launchd has read the file already, and gui/501 will share that table.
        t = self.tablet(u501=seeded())
        (t.root / 'domains/user.501').touch()
        self.assertEqual(t.boot(), 0)
        self.assertIn('enable user/501/com.apple.bird', t.changes())
        self.assertFalse([call for call in t.changes() if not call.startswith('enable user/501/')])
        self.assertEqual(t.off(), [])

    def test_a_run_that_was_cut_is_finished_at_the_next_boot(self):
        for step in ('enable com.apple.bird', 'bootstrap com.apple.mediastream.mstreamd'):
            t = self.tablet(u501=seeded())
            t.session()
            verb, label = step.split()
            (t.root / 'cut').write_text(f'{verb} {label if verb == "enable" else ""}\n')
            self.assertNotEqual(t.boot(), 0)
            self.assertIn('open', t.record().values())
            t.shut_down()
            (t.root / 'cut').write_text('')
            self.assertEqual(t.boot(), 0)   # the table no longer looks like the seed's; the record does
            self.assertEqual((t.off(), set(t.record().values())), ([], {'restored'}))
            self.assertEqual(t.session(), sorted(JOBS))

    def test_a_refused_change_is_a_failure_and_stays_open(self):
        t = self.tablet(u501=seeded())
        t.session()
        (t.root / 'fail').write_text('enable com.apple.bird\n')
        self.assertEqual(t.boot(), 1)   # PianoHelper starts a failed step again
        self.assertEqual({label for label, word in t.record().items() if word == 'open'}, {'com.apple.bird'})
        (t.root / 'fail').write_text('')
        self.assertEqual((t.boot(), t.off()), (0, []))

    def test_after_the_login_task_of_desk4(self):
        given = [(label, 'disabled', 'restored') for label in PHOTOS + SEED[:2]]
        table = {**{label: False for label in PHOTOS + SEED[:2]}, **{label: True for label in SEED[2:]}}
        t = self.tablet(u501={**table, 'com.apple.bird': True})   # and iCloud Drive switched off since
        t.earlier_task(501, *given)
        self.assertEqual((t.boot(), t.off()), (0, ['com.apple.bird']))
        # Cut in the middle: the open one and Find My's are due.
        t = self.tablet(u501={**table, 'com.apple.bird': True})
        t.earlier_task(501, *(line for line in given if line[0] != 'com.apple.bird'), ('com.apple.bird', 'disabled', 'open'))
        self.assertEqual((t.boot(), t.off()), (0, []))
        # Its --rollback was used, or it kept the user's table: nothing is due.
        for lines in ([(label, 'disabled', 'returned') for label in PHOTOS + SEED[:2]], [(*given[0][:2], 'restored'), (*given[1][:2], 'returned')],
                      [(label, 'disabled', 'kept') for label in PHOTOS + SEED[:2]]):
            t = self.tablet(u501=seeded())
            t.earlier_task(501, *lines)
            self.assertEqual((t.boot(), t.off(), t.record()), (0, sorted(JOBS), None))

    def test_rollback_and_it_stays(self):
        t = self.tablet(u501=seeded(photos=False), u502={'com.apple.bird': True})
        before = t.table()
        self.assertEqual(t.boot(), 0)
        t.session()
        self.assertEqual(t.boot('--rollback'), 0)
        self.assertEqual((t.table(), t.loaded(), t.off(502)), (before, sorted(PHOTOS), ['com.apple.bird']))
        t.shut_down()
        self.assertEqual((t.boot(), t.table()), (0, before))

    def test_waits_for_the_other_boot_step_that_edits_the_file(self):
        t = self.tablet(u501=seeded())
        (t.root / 'state').mkdir()
        holder = subprocess.Popen(['/usr/bin/lockf', '-k', str(t.root / 'state/launchd-overrides.lock'), '/bin/cat'],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        holder.stdin.write(b'held\n')
        holder.stdin.flush()
        holder.stdout.readline()
        child = subprocess.Popen(**t.command(), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        time.sleep(0.5)
        self.assertEqual((child.poll(), t.off()), (None, sorted(JOBS)))
        t.write(501, {**t.table(), 'com.example.other-step': True})   # what the other step had read, and its entry
        holder.communicate()
        self.assertEqual((child.wait(30), t.off()), (0, ['com.example.other-step']))
        child.communicate()

    def test_arguments(self):
        t = self.tablet(u501=seeded())
        self.assertEqual((t.boot('--other'), t.off()), (64, sorted(JOBS)))


class Sh(Checks, unittest.TestCase):
    shell = '/bin/sh'


class Dash(Checks, unittest.TestCase):
    shell = '/bin/dash'


IOREG = '''+-o chosen  <class IOService, id 0x100000115, registered, matched, active, busy 0 (0 ms), retain 9>
    {
      "piano-hw-serial" = <"%s">
      "mac-address-wifi0" = <%s>
      "name" = <"chosen">
    }
'''


class ComputerName(unittest.TestCase):
    def run_name(self, mac, serial, computer=None, boots=1, refuse=False):
        with tempfile.TemporaryDirectory() as folder:
            t = Tablet(folder)
            (t.root / 'ioreg.txt').write_text(IOREG % (serial, mac))
            if computer:
                (t.root / 'ComputerName').write_text(computer)
            t.tool('ioreg', '#!/bin/sh\ncat "$W/ioreg.txt"\n')
            t.tool('scutil', '#!/bin/sh\ncase $1 in --get) cat "$W/$2" 2> /dev/null ;; --set) %s printf %%s "$3" > "$W/$2" ;; esac\n' %
                   ('exit 1;' if refuse else ''))
            text = NAME.read_text()
            for old, new in (('/private/var/db/piano-userland', t.root / 'state'), ('/usr/sbin/scutil', t.root / 'bin/scutil'),
                             ('/usr/sbin/ioreg', t.root / 'bin/ioreg'), ('/usr/bin/logger', t.root / 'bin/logger')):
                self.assertIn(old, text)
                text = text.replace(old, str(new))
            for _ in range(boots):
                run = subprocess.run(['/bin/sh', '-c', text], env={'PATH': '/usr/bin:/bin', 'W': folder}, capture_output=True, text=True)
            names = [(t.root / key).read_text() if (t.root / key).exists() else None for key in ('ComputerName', 'LocalHostName')]
            return run.returncode, *names, (t.root / 'state/computer-name').exists()

    def test_two_tablets_have_two_names(self):
        # The product name is what macOS gives both; the address is a unit's.
        self.assertEqual(self.run_name('0c0d0e0fab12', '00112233', 'Xiaomi Pad 8 Pro'),
                         (0, 'Xiaomi Pad 8 Pro (AB12)', 'Xiaomi-Pad-8-Pro-AB12', True))
        self.assertEqual(self.run_name('0c0d0e0fab13', '00112233')[1], 'Xiaomi Pad 8 Pro (AB13)')

    def test_the_shared_placeholder_is_no_address(self):
        names = {self.run_name('025049414e01', serial)[1] for serial in ('00112233', '00112234')}
        self.assertEqual(len(names), 2)
        for name in names:
            self.assertRegex(name, r'\AXiaomi Pad 8 Pro \([0-9A-F]{4}\)\Z')
            self.assertNotRegex(name, '4E01|2233|2234')
        self.assertEqual(self.run_name('025049414e01', 'a1b2c3d4'), self.run_name('025049414e01', 'A1B2C3D4'))

    def test_a_name_somebody_gave_stays(self):
        self.assertEqual(self.run_name('0c0d0e0fab12', '00112233', 'Kitchen'), (0, 'Kitchen', None, True))
        with_time = self.run_name('0c0d0e0fab12', '00112233', 'Kitchen', boots=2)
        self.assertEqual(with_time[1:3], ('Kitchen', None))

    def test_no_identity_or_a_refused_change_is_tried_at_the_next_boot(self):
        self.assertEqual(self.run_name('025049414e01', '', 'Xiaomi Pad 8 Pro'), (0, 'Xiaomi Pad 8 Pro', None, False))
        self.assertEqual(self.run_name('0c0d0e0fab12', '00112233', refuse=True), (1, None, None, False))


def run_one(test):
    result = unittest.TestResult()
    test.run(result)
    return test.id(), [text for _, text in result.failures + result.errors]


if __name__ == '__main__':
    cases = [test for kind in (Sh, Dash, ComputerName) for test in unittest.defaultTestLoader.loadTestsFromTestCase(kind)]
    with ThreadPoolExecutor(6) as pool:
        results = list(pool.map(run_one, cases))
    for name, faults in results:
        for fault in faults:
            print(f'FAIL {name}\n{fault}')
    failed = sum(bool(faults) for _, faults in results)
    print(f'{len(results) - failed} of {len(results)} passed')
    sys.exit(bool(failed))
