#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang
# Copyright (c) 2026 yzddMr6 and contributors (cases of tests/image/test_project_links.py and test_seed_settings.py at
# 8ba1bacd308cd8c9f370867ffa0f331450a854c4, see services/NOTICE.full-services-1227.md)
"""Host tests for launchd's overrides: piano-boot-quiet.sh as it is, on a model of launchd, and the Data seed's part
(services/seed.py). Offline: launchctl, ioreg, pmset, notifyutil and stat are stubs; PlistBuddy is macOS's, on temporary files."""
import fcntl
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
try:
    import tomllib
except ModuleNotFoundError:
    from pip._vendor import tomli as tomllib

HERE = Path(__file__).resolve().parent
SCRIPT = Path(os.environ.get('BOOT_QUIET_SCRIPT', HERE / 'piano-boot-quiet.sh'))   # an older script, to see these tests fail
sys.path.insert(0, str(HERE / 'services'))
import seed  # noqa: E402

LISTED = (HERE / 'services/disabled-jobs').read_text()
RESTORED = (HERE / 'services/restored-jobs').read_text()
SYSTEM, ACCOUNT = seed.labels(LISTED)
BACK_SYSTEM, BACK_ACCOUNT = seed.labels(RESTORED)
# fairplayd and lskdd (2026-12-27): the collection keeps FairPlayIOKit, which they open.
FAIRPLAY = ("com.apple.fairplayd", "com.apple.lskdd")
FAIRPLAY_CLASS = 'com_apple_driver_FairPlayIOKit'
# fskitd mounts exFAT and FAT through lifs (W-548): off on a kernel without it.
FSKITD, LIFS_CLASS = 'com.apple.filesystems.fskitd', 'com_apple_filesystems_lifs'
A = 'com.apple.'

# The Data seeds: what an installed system's disabled.plist holds from each.
VM_SEED = [A + n for n in ('AppSSODaemon', 'security.cryptexd', 'filesystems.fskitd', 'msrpc.lsarpc', 'msrpc.mdssvc', 'msrpc.netlogon',
                           'msrpc.srvsvc', 'msrpc.wkssvc')]
DESK_SEED = [A + n for n in ('watchdogd', 'mobileactivationd', 'security.xprotectd', 'PerfPowerServices')]
# A tablet's system table on 2026-12-25 (launchctl print-disabled system, the disabled ones).
TABLET = [A + n for n in (
    'mobileactivationd', 'security.cryptexd', 'CSCSupportd', 'accessoryupdaterd', 'PerfPowerServices', 'filesystems.fskitd', 'watchdogd',
    'mdmclient.daemon.runatboot', 'ftpd', 'prngseedd', 'powerdatad', 'fairplayd', 'AppSSODaemon', 'security.xprotectd', 'SubmitDiagInfo',
    'lskdd', 'nfcd')]
# What the quiet policy before the list recorded there.
OLD_RECEIPT = ''.join(f'{dom}\t{A}{label}\t{orig}\n' for dom, label, orig in [
    ('system', 'prngseedd', 'default'), ('system', 'lskdd', 'true'), ('system', 'fairplayd', 'default'),
    ('system', 'SubmitDiagInfo', 'default'), ('system', 'powerdatad', 'default'), ('gui/501', 'mediaanalysisd', 'default'),
    ('gui/501', 'ap.adprivacyd', 'default'), ('gui/501', 'parsec-fbf', 'default')])

LAUNCHCTL = r'''#!/bin/sh
printf '%s\n' "$*" >> "$STUB/calls"
cmd=$1 target=$2
[ "$cmd" != kickstart ] || target=$3
case $target in
  system) dom=system label= ;;
  system/*) dom=system label=${target#system/} ;;
  gui/*/*|user/*/*) dom=${target%/*} label=${target##*/} ;;
  *) dom=$target label= ;;
esac
grep -qx "$dom" "$STUB/domains" || exit 113
table=$STUB/table.${dom#*/}
job=$STUB/loaded.$(echo "$dom" | tr / .)/$label
grep -qxF "$cmd $dom/$label" "$STUB/fail" && exit 1
case $cmd in
print)
  [ -n "$label" ] || exit 0
  [ -f "$job" ] || exit 113
  printf '%s/%s = {\n\tstate = %s\n}\n' "$dom" "$label" "$(cat "$job")" ;;
print-disabled)
  printf 'disabled services = {\n'; awk '{ printf "\t\"%s\" => %s\n", $1, $2 }' "$table"; printf '}\n' ;;
disable|enable)
  awk -v l="$label" '$1 != l' "$table" > "$table.new"; echo "$label ${cmd}d" >> "$table.new"; mv -f "$table.new" "$table" ;;
bootout) [ -f "$job" ] || exit 3; rm -f "$job" ;;
bootstrap)
  label=${3##*/} label=${label%.plist} job=$job/$label
  ! grep -qx "$label disabled" "$table" && ! [ -f "${job%/*}/$label" ] || exit 5
  echo running > "$STUB/loaded.$(echo "$dom" | tr / .)/$label" ;;
kickstart) [ -f "$job" ] || exit 113 ;;
*) exit 2 ;;
esac
'''
IOREG = '#!/bin/sh\n[ "$1 $3 $4" = "-rc -d 1" ] || exit 2\ngrep -x "$2" "$STUB/classes"\nexit 0\n'
STAT = '#!/bin/sh\n[ "$1 $2" = "-f %u" ] && cat "$3/.uid" 2>/dev/null\n'
PMSET = r'''#!/bin/sh
printf '%s\n' "$*" >> "$STUB/pmset"
case $* in
'-g custom') printf 'Battery Power:\n powernap 0\n'; [ ! -f "$STUB/powernap" ] || printf 'AC Power:\n powernap %s\n' "$(cat "$STUB/powernap")" ;;
'-c powernap 1') echo 1 > "$STUB/powernap" ;;
esac
'''


class Tablet:
    """A Data volume and its launchd. A job is loaded at boot (system) or login (agents) unless its override is disabled."""
    def __init__(self, test, system=(), accounts=None, receipt=None, applied=None, listed=LISTED, restored=RESTORED, records=None):
        tmp = tempfile.TemporaryDirectory(prefix='boot-quiet-')
        test.addCleanup(tmp.cleanup)
        self.stub, self.root, bins = (Path(tmp.name) / n for n in ('stub', 'root', 'bin'))
        self.db = self.root / seed.OVERRIDES
        self.state = self.root / 'private/var/db/piano-userland/boot-quiet'
        for path in (self.stub, bins, self.db, self.root / 'usr/local/libexec', self.root / 'Users',
                     self.root / 'System/Library/LaunchDaemons', self.root / 'System/Library/LaunchAgents'):
            path.mkdir(parents=True)
        for name, text in (('launchctl', LAUNCHCTL), ('ioreg', IOREG), ('stat', STAT), ('pmset', PMSET),
                           ('logger', '#!/bin/sh\n'), ('notifyutil', '#!/bin/sh\n')):
            (bins / name).write_text(text)
            (bins / name).chmod(0o755)
        for name in ('calls', 'classes', 'fail', 'pmset'):
            (self.stub / name).write_text('')
        self.env = {'PATH': f'{bins}:/usr/bin:/bin', 'STUB': str(self.stub), 'PIANO_USERLAND_ROOT': str(self.root),
                    'PIANO_BOOT_QUIET_NO_ROOT': '1'}
        self.install(listed, restored)
        self.write(self.db / 'disabled.plist', dict.fromkeys(system, True) if not isinstance(system, dict) else system)
        for uid, table in (accounts if accounts is not None else {501: {}}).items():
            self.account(uid)
            if table is not None:
                self.write(self.db / f'disabled.{uid}.plist', table)
        for name, text in {'receipt': receipt, 'applied': applied, **(records or {})}.items():
            if text is not None:
                self.state.mkdir(parents=True, exist_ok=True)
                (self.state / f'{name}.tsv').write_text(text)
        self.sessions = {}

    @staticmethod
    def write(path, table):
        path.write_bytes(plistlib.dumps(table))

    def install(self, listed, restored=RESTORED):
        (self.root / 'usr/local/libexec/piano-disabled-jobs').write_text(listed)
        (self.root / 'usr/local/libexec/piano-restored-jobs').write_text(restored)
        for text in (listed, restored):
            for kind, labels in zip(('Daemons', 'Agents'), seed.labels(text)):
                for label in labels:
                    self.job(kind, label)
        self.job('Agents', A + 'campo')

    def job(self, kind, label):
        (self.root / f'System/Library/Launch{kind}/{label}.plist').write_text('<plist/>')

    def account(self, uid):
        home = self.root / f'Users/u{uid}'
        home.mkdir()
        (home / '.uid').write_text(f'{uid}\n')

    def classes(self, *names):
        (self.stub / 'classes').write_text(''.join(f'{n}\n' for n in names))

    def fail(self, *commands):
        (self.stub / 'fail').write_text(''.join(f'{c}\n' for c in commands))

    def _load(self, dom, kind, file, force=()):
        table = plistlib.loads(file.read_bytes()) if file.exists() else {}
        (self.stub / f'table.{dom.split("/")[-1]}').write_text(
            ''.join(f'{label} {"disabled" if off else "enabled"}\n' for label, off in table.items()))
        jobs = self.stub / f'loaded.{dom.replace("/", ".")}'
        shutil.rmtree(jobs, ignore_errors=True)
        jobs.mkdir()
        for plist in (self.root / f'System/Library/Launch{kind}').iterdir():
            if not table.get(plist.stem) or plist.stem in force:
                (jobs / plist.stem).write_text('not running')

    def boot(self, *sessions, mode='--boot'):
        """launchd starts (it loads mobileactivationd whatever its override says), the boot job runs, SESSIONS were up already."""
        (self.stub / 'domains').write_text('system\n')
        self._load('system', 'Daemons', self.db / 'disabled.plist', force=[A + 'mobileactivationd'])
        for uid in sessions:
            self.login(uid)
        return self.run(mode)

    def login(self, uid, kind='gui'):
        with (self.stub / 'domains').open('a') as f:
            f.write(f'{kind}/{uid}\n')
        self._load(f'{kind}/{uid}', 'Agents' if kind == 'gui' else 'None', self.db / f'disabled.{uid}.plist') if kind == 'gui' else \
            (self.stub / f'table.{uid}').write_text('')

    def run(self, mode='--boot'):
        (self.stub / 'calls').write_text('')
        done = subprocess.run(['/bin/sh', str(SCRIPT), mode], env=self.env, capture_output=True, text=True, timeout=45)
        self.shutdown()
        return done

    def shutdown(self):
        """What launchd keeps of its tables: the files."""
        for table in self.stub.glob('table.*'):
            uid = table.name.split('.', 1)[1]
            file = self.db / ('disabled.plist' if uid == 'system' else f'disabled.{uid}.plist')
            entries = dict(line.split() for line in table.read_text().splitlines())
            if entries or file.exists():
                self.write(file, {label: state == 'disabled' for label, state in entries.items()})

    def table(self, uid='system'):
        file = self.db / ('disabled.plist' if uid == 'system' else f'disabled.{uid}.plist')
        return plistlib.loads(file.read_bytes()) if file.exists() else {}

    def off(self, uid='system'):
        return {label for label, off in self.table(uid).items() if off}

    def loaded(self, label, dom='system'):
        return (self.stub / f'loaded.{dom.replace("/", ".")}' / label).exists()

    def set(self, label, off, uid='system'):
        """The user's own launchctl disable or enable."""
        self.write(self.db / ('disabled.plist' if uid == 'system' else f'disabled.{uid}.plist'), {**self.table(uid), label: off})

    def calls(self, *verbs):
        """The calls that change something, or the ones of VERBS."""
        verbs = verbs or ('enable', 'disable', 'bootout', 'bootstrap', 'kickstart')
        return [c for c in (self.stub / 'calls').read_text().splitlines() if c.split()[0] in verbs]

    def record(self, name='applied'):
        path = self.state / f'{name}.tsv'
        return [tuple(line.split('\t')) for line in path.read_text().splitlines()] if path.exists() else None

    def client(self, label, works=True, dom='system'):
        """What a client that looks LABEL's service up gets: launchd knows a loaded job only, and retries one that cannot start."""
        if not self.loaded(label, dom):
            return 'fails at once'
        return 'is answered' if works else 'waits for a retry every 10 s'


class Upgrade(unittest.TestCase):
    """A system whose seed and policy are older than the record."""
    def test_a_tablet_gets_back_what_our_seeds_had_off(self):
        pad = Tablet(self, TABLET, {501: dict.fromkeys([A + 'mediaanalysisd', A + 'duetexpertd'], True)}, receipt=OLD_RECEIPT)
        pad.job('Agents', A + 'mediaanalysisd')   # Apple's plist remains installed when Piano stops naming the job.
        before = pad.client(A + 'nfcd'), pad.client(A + 'accessoryupdaterd')
        done = pad.boot()
        self.assertEqual(before, ('fails at once',) * 2)
        for name in ('nfcd', 'accessoryupdaterd'):
            self.assertIs(pad.table()[A + name], False, name)
            self.assertEqual(pad.client(A + name), 'is answered', name)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        # What Apple or others have off, and the usage history's own row, are not ours.
        self.assertEqual(pad.off(), {*SYSTEM, *(A + n for n in ('CSCSupportd', 'mdmclient.daemon.runatboot', 'ftpd', 'PerfPowerServices'))})
        pad.login(501)
        self.assertEqual(pad.client(A + 'duetexpertd', dom='gui/501'), 'is answered')
        self.assertIs(pad.table(501)[A + 'mediaanalysisd'], False)
        self.assertEqual(pad.client(A + 'mediaanalysisd', dom='gui/501'), 'is answered')

    def test_the_first_seeds_and_the_quiet_image(self):
        for name, table in (('VM and desk', VM_SEED + DESK_SEED), ('quiet', DESK_SEED + [A + 'audiomxd'])):
            with self.subTest(name):
                pad = Tablet(self, table)
                self.assertEqual(pad.boot().returncode, 0)
                self.assertEqual(pad.off(), {*SYSTEM, A + 'PerfPowerServices'})
                self.assertTrue(all(pad.loaded(job) for job in BACK_SYSTEM))

    def test_the_three_that_abort_go_off_again(self):
        # Batch E (2026-12-28) gave them back; the login window then waited for AppSSODaemon behind the boot logo.
        three = [A + n for n in ('AppSSODaemon', 'security.cryptexd', 'filesystems.fskitd')]
        old = '\n'.join(line for line in LISTED.splitlines() if line.split(' ')[0] not in three) + '\n'
        pad = Tablet(self, TABLET, listed=old, restored=RESTORED + '\n'.join(three) + '\n')
        self.assertEqual(pad.boot().returncode, 0)
        self.assertTrue(all(pad.loaded(job) for job in three))
        pad.install(LISTED)
        self.assertEqual(pad.boot().returncode, 0)
        self.assertLessEqual(set(three), pad.off())
        self.assertEqual([pad.client(job, works=False) for job in three], ['fails at once'] * 3)

    def test_given_back_once(self):
        pad = Tablet(self, TABLET)
        pad.boot()
        pad.set(A + 'msrpc.lsarpc', True)
        pad.set(A + 'nfcd', True)
        self.assertEqual(pad.boot().returncode, 0)
        self.assertLessEqual({A + 'msrpc.lsarpc', A + 'nfcd'}, pad.off())

    def test_what_the_earlier_helper_settled_is_the_users(self):
        # It gave both back; the user turned them off afterwards. An open or "kept" line is not settled.
        records = {'r1-restore': f'system\t{A}csrutil.report\ttrue\nsystem\t{A}usbctelemetryd\tkept\n',
                   'r2-restore': f'gui/501\t{A}duetexpertd\ttrue\nsystem\t{A}nfcd\t\n'}
        pad = Tablet(self, [A + 'csrutil.report', A + 'usbctelemetryd', A + 'nfcd'], {501: {A + 'duetexpertd': True}}, records=records)
        self.assertEqual(pad.boot().returncode, 0)
        self.assertEqual(pad.off() - set(SYSTEM), {A + 'csrutil.report'})
        self.assertIn(A + 'duetexpertd', pad.off(501))

    def test_labels_earlier_policies_named_follow_the_receipt(self):
        receipt = OLD_RECEIPT + f'gui/501\t{A}tipsd\tdefault\ngui/501\t{A}gamed\ttrue\n'
        pad = Tablet(self, [], {501: {A + 'tipsd': True, A + 'gamed': True}}, receipt=receipt)
        done = pad.boot()
        self.assertEqual(pad.off(501), {*ACCOUNT, A + 'gamed'})
        self.assertIn(f'left gui/501/{A}gamed as it is', done.stdout)
        self.assertEqual({label for _, label, _ in pad.record('receipt')}, {*SYSTEM, *ACCOUNT})

    def test_the_users_own_choices_are_never_written(self):
        mine = {'com.openssh.sshd': True, A + 'screensharing': False, A + 'smbd': True}
        pad = Tablet(self, {**dict.fromkeys(TABLET, True), **mine}, {501: {'my.agent': True}})
        for _ in range(2):
            self.assertEqual(pad.boot().returncode, 0)
            self.assertFalse([c for c in pad.calls() if any(m in c for m in mine)])
        self.assertEqual({k: pad.table()[k] for k in mine}, mine)
        self.assertIs(pad.table(501)['my.agent'], True)


class Clients(unittest.TestCase):
    def test_who_waits_and_who_does_not(self):
        pad = Tablet(self, [A + 'audiomxd', *VM_SEED], {501: {A + 'duetexpertd': True}})
        (pad.stub / 'domains').write_text('system\n')
        pad._load('system', 'Daemons', pad.db / 'disabled.plist')
        # Before: App Store's player asks lskdd, which waits for mobileactivationd, a job that cannot start.
        self.assertEqual(pad.client(A + 'mobileactivationd', works=False), 'waits for a retry every 10 s')
        self.assertEqual(pad.boot(501).returncode, 0)
        self.assertEqual(pad.client(A + 'mobileactivationd', works=False), 'fails at once')
        for who, label, dom in (('MediaRemote', 'audiomxd', 'system'), ('File sharing', 'msrpc.lsarpc', 'system'),
                                ('Apps', 'duetexpertd', 'gui/501')):
            self.assertEqual(pad.client(A + label, dom=dom), 'is answered', who)
        # Siri AI was up with a dead connection to the Apps grid's service.
        self.assertIn(f'kickstart -k gui/501/{A}campo', pad.calls())

    def test_only_a_running_watchdogd_stays_until_the_next_boot(self):
        pad = Tablet(self)
        pad.boot()
        for label in (A + 'watchdogd', A + 'mobileactivationd', A + 'prngseedd'):
            (pad.stub / f'loaded.system/{label}').write_text('running')
        self.assertEqual(pad.run().returncode, 0)
        self.assertTrue(pad.loaded(A + 'watchdogd'))   # stopping it panics the kernel
        self.assertFalse(pad.loaded(A + 'mobileactivationd') or pad.loaded(A + 'prngseedd'))
        (pad.stub / f'loaded.system/{A}watchdogd').write_text('not running')
        pad.run()
        self.assertFalse(pad.loaded(A + 'watchdogd'))


class Record(unittest.TestCase):
    """The list as last applied (the reference's cases)."""
    def test_a_job_the_list_no_longer_has_is_enabled(self):
        pad = Tablet(self, ['a.job', 'dropped.job', 'com.openssh.sshd'], applied='system\ta.job\nsystem\tdropped.job\n',
                     listed='a.job\n', restored='')
        pad.job('Daemons', 'dropped.job')
        self.assertEqual(pad.boot().returncode, 0)
        self.assertEqual(pad.off(), {'a.job', 'com.openssh.sshd'})
        self.assertTrue(pad.loaded('dropped.job'))
        self.assertEqual(pad.record(), [('system', 'a.job')])

    def test_mediaanalysis_returns_on_an_installed_system(self):
        label = A + 'mediaanalysisd'
        pad = Tablet(self, [], {501: {label: True}}, applied=f'gui/501\t{label}\n')
        pad.job('Agents', label)
        self.assertEqual(pad.boot(501).returncode, 0)
        self.assertIs(pad.table(501)[label], False)
        self.assertTrue(pad.loaded(label, 'gui/501'))
        self.assertNotIn(('gui/501', label), pad.record())

    def test_a_job_the_seed_had_off_comes_back_when_its_line_goes(self):
        # Its receipt says "true": the seed's disable, not a person's. The earlier helper left such a job off for good.
        pad = Tablet(self, ['a.job', 'b.job'], listed='a.job\nb.job  # harm\n', restored='')
        pad.boot()
        self.assertEqual(pad.record('receipt'), [('system', 'a.job', 'true'), ('system', 'b.job', 'true')])
        pad.install('a.job\n', '')
        self.assertEqual(pad.boot().returncode, 0)
        self.assertEqual(pad.off(), {'a.job'})
        self.assertTrue(pad.loaded('b.job'))
        self.assertEqual(pad.record('receipt'), [('system', 'a.job', 'true')])

    def test_comments_are_not_jobs(self):
        pad = Tablet(self, listed='# why\n\na.job  # reason\n', restored='')
        self.assertEqual(pad.boot().returncode, 0)
        self.assertEqual(pad.calls('disable'), ['disable system/a.job'])
        self.assertEqual(pad.record(), [('system', 'a.job')])

    def test_a_second_boot_changes_nothing(self):
        pad = Tablet(self, TABLET, {501: {}, 502: None})
        pad.boot()
        pad.boot()
        stamps = {p: p.stat().st_mtime_ns for p in pad.state.glob('*.tsv')}
        accounts = {uid: pad.table(uid) for uid in (501, 502)}
        self.assertEqual(pad.boot().returncode, 0)
        self.assertEqual(pad.calls(), [f'bootout system/{A}mobileactivationd'])   # launchd loads it at every boot
        self.assertEqual({p: p.stat().st_mtime_ns for p in stamps}, stamps)
        self.assertEqual({uid: pad.table(uid) for uid in (501, 502)}, accounts)

    def test_only_an_empty_apple_internal_folder_goes(self):
        pad = Tablet(self, TABLET)
        folder = pad.root / 'System/Volumes/Data/AppleInternal'
        folder.mkdir(parents=True)
        self.assertEqual(pad.boot().returncode, 0)
        self.assertFalse(folder.exists())
        folder.mkdir()
        (folder / 'mine').write_text('')
        self.assertEqual(pad.boot().returncode, 0)
        self.assertTrue((folder / 'mine').exists())

    def test_a_refused_change_is_tried_again(self):
        pad = Tablet(self, [A + 'msrpc.lsarpc'])
        pad.fail(f'enable system/{A}msrpc.lsarpc', f'disable system/{A}prngseedd')
        done = pad.boot()
        self.assertEqual(done.returncode, 1)
        self.assertIn('errors=2', done.stdout)
        self.assertTrue(pad.loaded(A + 'nfcd'))   # the others are not held up
        self.assertEqual(pad.run('--status').returncode, 1)
        pad.fail()
        self.assertEqual(pad.boot().returncode, 0)
        self.assertEqual(pad.off(), set(SYSTEM))
        self.assertEqual({label for _, label in pad.record()}, {*SYSTEM, *ACCOUNT})


class Accounts(unittest.TestCase):
    def test_agents_are_written_for_accounts_without_a_session(self):
        # At boot no account is logged in: launchd reads disabled.<uid>.plist when it creates the session.
        pad = Tablet(self, [], {0: None, 501: {'b.agent': True, 'user.choice': True}, 502: None}, listed='gui/a.agent\n', restored='',
                     applied='gui/501\tb.agent\n')
        self.assertEqual(pad.boot().returncode, 0)
        self.assertEqual(pad.table(501), {'a.agent': True, 'b.agent': False, 'user.choice': True})
        self.assertEqual(pad.table(502), {'a.agent': True})
        self.assertEqual(pad.table(0), {})
        self.assertFalse(pad.calls())
        self.assertEqual((pad.db / 'disabled.502.plist').stat().st_mode & 0o777, 0o644)
        pad.login(502)
        self.assertFalse(pad.loaded('a.agent', 'gui/502'))

    def test_agents_also_go_to_a_running_session(self):
        pad = Tablet(self, [], {501: None, 502: {'b.agent': True}}, listed='gui/a.agent\n', restored='', applied='gui/502\tb.agent\n')
        pad.job('Agents', 'b.agent')
        self.assertEqual(pad.boot(502).returncode, 0)
        self.assertEqual(pad.table(502), {'a.agent': True, 'b.agent': False})
        self.assertFalse(pad.loaded('a.agent', 'gui/502'))
        self.assertTrue(pad.loaded('b.agent', 'gui/502'))
        self.assertNotIn('disable gui/501/a.agent', pad.calls())

    def test_a_background_session_shares_the_table(self):
        pad = Tablet(self, listed='gui/a.agent\n', restored='')
        (pad.stub / 'domains').write_text('system\n')
        (pad.stub / 'table.system').write_text('')
        pad.login(501, 'user')
        self.assertEqual(pad.run().returncode, 0)
        self.assertEqual(pad.calls(), ['disable user/501/a.agent'])

    def test_another_writer_of_the_files_goes_first(self):
        pad = Tablet(self)
        lock = pad.state.parent / 'launchd-overrides.lock'
        lock.parent.mkdir(parents=True, exist_ok=True)
        (pad.stub / 'domains').write_text('system\n')
        (pad.stub / 'table.system').write_text('')
        with lock.open('a') as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            script = subprocess.Popen(['/bin/sh', str(SCRIPT), '--boot'], env=pad.env, stdout=subprocess.PIPE, text=True)
            with self.assertRaises(subprocess.TimeoutExpired):
                script.wait(timeout=3)
            self.assertFalse((pad.db / 'disabled.501.plist').exists() and pad.off(501))
        self.assertIn('PASS', script.communicate(timeout=45)[0])
        self.assertEqual(pad.off(501), set(ACCOUNT))

    def test_an_account_made_later_gets_the_list_at_the_next_boot(self):
        pad = Tablet(self)
        pad.boot()
        pad.account(503)
        pad.boot()
        self.assertEqual(pad.off(503), set(ACCOUNT))
        self.assertEqual({dom for dom, _ in pad.record()}, {'system', 'gui/501', 'gui/503'})


class Drivers(unittest.TestCase):
    """Kernel and userland are installed separately: a job is held while the driver it needs is missing."""
    JOBS = set(FAIRPLAY)

    def test_a_kernel_that_brings_the_driver_gives_the_jobs_back(self):
        pad = Tablet(self, TABLET, receipt=OLD_RECEIPT)
        pad.boot()
        self.assertLessEqual(self.JOBS, pad.off())
        pad.classes(FAIRPLAY_CLASS)
        self.assertEqual(pad.boot().returncode, 0)
        self.assertFalse(self.JOBS & pad.off())
        self.assertTrue(all(pad.loaded(job) for job in self.JOBS))
        pad.classes()   # and an older kernel holds them again
        self.assertEqual(pad.boot().returncode, 0)
        self.assertLessEqual(self.JOBS, pad.off())
        self.assertFalse(any(pad.loaded(job) for job in self.JOBS))

    def test_fskitd_runs_on_a_kernel_with_lifs_only(self):
        pad = Tablet(self, TABLET, receipt=OLD_RECEIPT)
        self.assertEqual(pad.boot().returncode, 0)
        self.assertIn(FSKITD, pad.off())
        self.assertEqual(pad.client(FSKITD, works=False), 'fails at once')
        pad.classes(LIFS_CLASS)
        self.assertEqual(pad.boot().returncode, 0)
        self.assertNotIn(FSKITD, pad.off())
        self.assertEqual(pad.client(FSKITD), 'is answered')
        pad.classes()
        self.assertEqual(pad.boot().returncode, 0)
        self.assertIn(FSKITD, pad.off())

    def test_both_at_once_and_then_the_users_choice(self):
        pad = Tablet(self, TABLET, receipt=OLD_RECEIPT)
        pad.classes(FAIRPLAY_CLASS, 'EndpointSecurityDriver')
        pad.boot()
        self.assertFalse((self.JOBS | {A + 'security.xprotectd'}) & pad.off())
        self.assertTrue(pad.loaded(A + 'security.xprotectd'))
        pad.set(A + 'fairplayd', True)
        pad.boot()
        self.assertIn(A + 'fairplayd', pad.off())


class Rollback(unittest.TestCase):
    def test_every_override_as_it_was_found(self):
        pad = Tablet(self, DESK_SEED, {501: {}, 502: None})
        pad.boot()
        pad.login(501)
        done = pad.run('--rollback')
        self.assertEqual(done.returncode, 0, done.stdout)
        self.assertEqual(pad.off(), set(DESK_SEED))
        self.assertFalse(pad.off(501) | pad.off(502))
        self.assertTrue(pad.loaded(A + 'prngseedd'))
        self.assertNotIn(A + 'mediaanalysisd', pad.table(501))
        self.assertIsNone(pad.record('receipt'))
        # Installed again, it holds the list again and takes no later choice for an old disable.
        pad.set(A + 'msrpc.lsarpc', True)
        self.assertEqual(pad.boot().returncode, 0)
        self.assertEqual(pad.off(), {*SYSTEM, A + 'PerfPowerServices', A + 'msrpc.lsarpc'})

    def test_a_failure_keeps_its_entry(self):
        pad = Tablet(self)
        pad.boot()
        pad.fail(f'enable system/{A}prngseedd')
        self.assertEqual(pad.run('--rollback').returncode, 1)
        self.assertEqual(pad.record('receipt'), [('system', A + 'prngseedd', 'default')])
        pad.fail()
        self.assertIn('RESTORED count=1', pad.run('--rollback').stdout)

    def test_a_boot_while_the_installer_takes_the_policy_off(self):
        pad = Tablet(self, records={'x': ''})
        (pad.state / 'retiring').touch()
        self.assertIn('paused for installer rollback', pad.boot().stdout)
        self.assertFalse(pad.calls())
        self.assertIsNone(pad.record())

    def test_the_old_power_nap_override(self):
        for now, saved, after, code, gone in ((0, 1, 1, 0, True), (1, 0, 1, 0, True), (0, 0, 0, 0, True), (None, 1, None, 0, False),
                                              (0, 7, 0, 1, False)):
            with self.subTest(now=now, saved=saved):
                pad = Tablet(self, records={'x': ''})
                (pad.state / 'powernap.orig').write_text(f'{saved}\n')
                if now is not None:
                    (pad.stub / 'powernap').write_text(f'{now}\n')
                self.assertEqual(pad.boot().returncode, code)
                self.assertEqual(int((pad.stub / 'powernap').read_text()) if now is not None else None, after)
                self.assertIs((pad.state / 'powernap.orig').exists(), not gone)


class Reports(unittest.TestCase):
    def test_dry_run_and_status(self):
        pad = Tablet(self, TABLET, {501: {A + 'mediaanalysisd': True}}, receipt=OLD_RECEIPT)
        pad.job('Agents', A + 'mediaanalysisd')
        before = pad.table(), pad.calls(), pad.state.exists()
        plan = pad.boot(mode='--dry-run')
        self.assertIn(f'ENABLE  system/{A}nfcd\n', plan.stdout)
        self.assertIn(f'ENABLE  gui/501/{A}mediaanalysisd\n', plan.stdout)
        self.assertNotIn(f'DISABLE gui/501/{A}mediaanalysisd', plan.stdout)
        self.assertEqual((pad.table(), pad.calls(), pad.state.exists()), before)
        self.assertIn('NOT_APPLIED', pad.run('--status').stdout)
        pad.boot()
        status = pad.run('--status')
        self.assertEqual(status.returncode, 0, status.stdout)
        self.assertIn(f'PASS ok={len(SYSTEM) + len(ACCOUNT)} ', status.stdout)
        pad.classes(FAIRPLAY_CLASS)
        self.assertIn('pending=2', pad.run('--status').stdout)
        pad.classes()
        pad.set(A + 'prngseedd', False)
        pad.boot(mode='--status')
        drift = pad.run('--status')
        self.assertEqual(drift.returncode, 1)
        self.assertIn(f'DRIFT system/{A}prngseedd override=false, loaded', drift.stdout)

    def test_usage(self):
        for arguments in ([], ['--boot', '--apply'], ['--uid']):
            self.assertEqual(subprocess.run(['/bin/sh', str(SCRIPT), *arguments], capture_output=True).returncode, 2)


class Lists(unittest.TestCase):
    # Services the desktop, the user's data and the accounts need, local neural-engine work, and other rows' own policies.
    KEEP = [A + n for n in '''airportd bluetoothd audio.coreaudiod audiomxd WindowServer loginwindow dasd metadata.mds metadata.mds.index
        metadata.mds.scan photolibraryd cloudphotod photoanalysisd mediaanalysisd mobileassetd cloudd syncdefaultsd identityservicesd bird analyticsd
        chronod GamePolicyAgent GameController.gamecontrollerd WindowManager.agent usernoted siriactionsd weatherd homed tmp_cleaner newsyslog
        smb.preferences apsd routined passd campo aned aneuserd modelmanagerd modelcatalogd ModelCatalogAgent assistantd suggestd tipsd
        newsd gamed amsengagementd intelligenceplatformd PerfPowerServices PerfPowerServicesExtended SoftwareUpdateNotificationManager
        msrpc.echosvc'''.split()]

    def test_the_list_holds_harm_only(self):
        self.assertFalse({*SYSTEM, *ACCOUNT} & {*self.KEEP, *BACK_SYSTEM, *BACK_ACCOUNT})
        for line in filter(None, LISTED.splitlines()):
            self.assertRegex(line, r'^#|^(gui/)?com\.apple\.[\w.-]+( \w+)?  # \S')
        jobs = [line.split()[0] for line in (LISTED + RESTORED).splitlines() if line and line[0] != '#']
        self.assertEqual(len(jobs), len(set(jobs)))

    def test_the_kernel_is_not_asked_to_refuse_a_job(self):
        # An exec that fails leaves the job loaded, and its clients wait: launchd's override is the one mechanism.
        self.assertNotIn('k27-deny-exec', SCRIPT.read_text())
        self.assertFalse(re.search(r'^[A-Z_]+=.\ncom\.apple', SCRIPT.read_text(), re.M), 'a list in the script')

    def test_fairplay_jobs_wait_for_their_driver(self):
        # full-account: the collection keeps FairPlayIOKit, which both open; without its service they are held, never dropped.
        lines = {line.split()[0]: line.split('#', 1)[0].split()[1:]
                 for line in LISTED.splitlines() if line and not line.startswith('#')}
        for job in FAIRPLAY:
            self.assertEqual(lines.get(job), [FAIRPLAY_CLASS], job)
        self.assertEqual(lines.get(FSKITD), [LIFS_CLASS])


class Unit(unittest.TestCase):
    def test_config_stages_the_lists_the_script_reads(self):
        # piano-boot-quiet.sh exits 1 on a tablet without readable lists: configs/userland.toml must stage both, at its paths.
        doc = tomllib.loads((HERE.parents[1] / 'configs/userland.toml').read_text())
        units = {u['name']: u for u in doc.get('unit', [])}
        lists = units.get('piano-job-lists')
        self.assertIsNotNone(lists, 'configs/userland.toml: piano-job-lists (the lists piano-boot-quiet.sh reads at boot)')
        self.assertTrue(lists.get('default_on'))
        self.assertEqual({f['source']: (f['dest'], f['mode'], f.get('build', 'copy')) for f in lists['file']},
                         {'tooling/userland/services/disabled-jobs': (seed.DISABLED, '0644', 'copy'),
                          'tooling/userland/services/restored-jobs': (seed.RESTORED, '0644', 'copy')})
        self.assertTrue(units['piano-boot-quiet']['default_on'])
        self.assertEqual({f['dest'] for f in units['piano-boot-quiet']['file']}, {seed.HELPER})
        reads = dict(re.findall(r'^(JOBS|RESTORED)=\$R(\S+)$', SCRIPT.read_text(), re.M))
        self.assertEqual(reads, {'JOBS': seed.DISABLED, 'RESTORED': seed.RESTORED})


class Seed(unittest.TestCase):
    def test_a_new_install(self):
        overrides = plistlib.loads(seed.launchd_overrides(plistlib.dumps({}), SYSTEM, BACK_SYSTEM))
        self.assertEqual(overrides, dict.fromkeys(SYSTEM, True))

    def test_a_carried_over_seed_keeps_its_other_entries(self):
        for fmt in (plistlib.FMT_BINARY, plistlib.FMT_XML):
            for media in (True, False):
                with self.subTest(fmt=fmt, media=media):
                    previous = plistlib.dumps({A + 'audiomxd': media, A + 'msrpc.lsarpc': True, 'other.job': True}, fmt=fmt)
                    updated = seed.launchd_overrides(previous, SYSTEM, BACK_SYSTEM)
                    overrides = plistlib.loads(updated)
                    self.assertEqual(updated[:6], previous[:6])
                    self.assertEqual(overrides.get(A + 'audiomxd'), None if media else False)
                    self.assertNotIn(A + 'msrpc.lsarpc', overrides)
                    self.assertIs(overrides['other.job'], True)
                    self.assertIs(overrides[A + 'mobileactivationd'], True)
                    self.assertEqual(seed.launchd_overrides(updated, SYSTEM, BACK_SYSTEM), updated)

    def test_the_mounted_seed_and_its_first_boot(self):
        pad = Tablet(self, VM_SEED + DESK_SEED, {501: {A + 'duetexpertd': True}})
        inode = (pad.db / 'disabled.plist').stat().st_ino
        self.assertEqual(seed.seed(pad.root, LISTED, RESTORED), [f'/{seed.OVERRIDES}/disabled.plist', f'/{seed.OVERRIDES}/disabled.501.plist'])
        self.assertEqual((pad.db / 'disabled.plist').stat().st_ino, inode)
        self.assertEqual(pad.off(), {*SYSTEM, A + 'PerfPowerServices'})
        self.assertEqual(pad.off(501), set(ACCOUNT))
        self.assertEqual(seed.seed(pad.root, LISTED, RESTORED), [])
        done = pad.boot()
        self.assertEqual(done.returncode, 0, done.stdout)
        self.assertEqual(pad.calls(), [f'bootout system/{A}mobileactivationd'])

    def test_a_seed_without_a_database_is_left_to_the_boot_script(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(seed.seed(tmp, LISTED, RESTORED), [])
            self.assertFalse(list(Path(tmp).rglob('*')))


if __name__ == '__main__':
    unittest.main()
