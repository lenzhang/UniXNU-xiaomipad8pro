#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""piano-update.sh on macOS's own tools (plutil, openssl, curl, shasum), with stand-ins for what touches the machine; then the whole
round between it, the server and the updater: update, confirm, fail, fall back."""
import json
import os
import plistlib
import shutil
import socket
import subprocess
import tarfile
import tempfile
import threading
import time
import unittest
from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
from pathlib import Path

import fixture
import updater
from fixture import keypair, make_package, make_volumes, pad1_disk, starts

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / 'piano-update.sh'
USERLAND = HERE.parents[1] / 'userland'
userland_stage = module_from_spec(spec_from_loader('stage', SourceFileLoader('stage', str(USERLAND / 'stage.py'))))
userland_stage.__loader__.exec_module(userland_stage)
# the session job as launchd starts it: what `piano-update boot` waits for
SESSION = ' '.join(plistlib.loads((HERE.parents[1] / 'userland/startup-jobs/com.unixnu.piano-session.plist').read_bytes())['ProgramArguments']).rpartition('/')[2]
FAKES = {
    'id': 'echo 0',
    'sysctl': '''case "$*" in
      "-n kern.bootargs") cat "$PAD/bootargs" ;;
      "-n kern.bootsessionuuid") cat "$PAD/session" 2>/dev/null ;;
      "-w machdep.piano_bootflag=11") [ -e "$PAD/old" ] || echo 176 > "$PAD/flag" ;;
      "-n machdep.piano_bootflag") cat "$PAD/flag" ;;
      "-w machdep.piano_bootguard_clear=1") echo 0 > "$PAD/guard" ;;
      "-n machdep.native_ufs_off_charge") cat "$PAD/charge" 2>/dev/null ;;
      "-w machdep.native_ufs_off_charge="*) [ ! -e "$PAD/refuse" ] && echo "${2#*=}" > "$PAD/charge" ;;
      *) exit 1 ;; esac''',
    'pgrep': f'[ "$2" = "{SESSION}" ] || kill $PPID', 'logger': 'exit 0', 'sync': 'exit 0', 'diskutil': 'exit 1',
    'shutdown': 'echo "$*" >> "$PAD/restarts"',
    'pmset': 'cat "$PAD/battery"',
    'ifconfig': 'echo "	ether 02:11:22:33:44:55 "',
    'lockf': 'exit 0',
}
# a stand-in for the kit's apply-update.sh: the archive becomes the installed stage, the one before stays as userland.prev
APPLY = '''P=$PIANO_USERLAND_ROOT/private/var/piano; rm -rf "$P/userland.prev"; mv "$P/userland" "$P/userland.prev"; mkdir "$P/userland"
cp "$1" "$P/userland/SHA256SUMS"; echo 'echo "--live done: ok"' > "$P/userland/install.sh"
sh "$P/userland/install.sh" > "$PIANO_USERLAND_ROOT/private/var/db/piano-userland/live.log"
'''


def sha(data):
    return fixture.hashlib.sha256(data).hexdigest()


INSTALLER = 'echo "--live done: ok"\n'
WHOLE = f'\n{sha(INSTALLER.encode())}  install.sh\n'      # what makes a stand-in stage's list one that shasum -c accepts


class Round(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = root = Path(self.tmp.name)
        self.key, self.public = keypair(root)
        self.store = root / 'store'
        self.esp, shared, self.boot = make_volumes(root / 'pad')
        self.mac = root / 'mac'
        (self.mac / 'Volumes').mkdir(parents=True)
        shared.rename(self.mac / 'Volumes/Shared')
        self.home = self.mac / 'Volumes/Shared/piano-update'
        for d in ('private/var/piano/userland', 'private/var/db/piano-userland', 'Library/Preferences'):
            (self.mac / d).mkdir(parents=True)
        self.stage('stage A')
        (root / 'bin').mkdir()
        for name, text in FAKES.items():
            path = root / 'bin' / name
            path.write_text('#!/bin/sh\n' + text + '\n')
            path.chmod(0o755)
        for name, text in {'bootargs': 'data-persist=2', 'flag': '0', 'guard': '82', 'battery': "Now drawing from 'AC Power'"}.items():
            (root / name).write_text(text)
        serve = module_from_spec(spec := spec_from_loader('serve', SourceFileLoader('serve', str(HERE.parents[1] / 'pipeline/serve'))))
        spec.loader.exec_module(serve)
        (self.store / 'blobs').mkdir(parents=True)
        (self.store / 'update-key.pub').write_bytes(self.public.read_bytes())
        self.server = serve.make_server(self.store, 0, '127.0.0.1')
        self.server.RequestHandlerClass.log_request = lambda *a: None
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.url = f'http://localhost:{self.server.server_address[1]}/{self.server.token}'
        self.assertEqual(self.tool('setup', 'pad1', self.url, input='home "net"\npass\\word 1\n')[0], 0)

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.tmp.cleanup()

    def stage(self, text):
        d = self.mac / 'private/var/piano/userland'
        (d / 'SHA256SUMS').write_text(text + WHOLE)
        (d / 'install.sh').write_text(INSTALLER)

    def tool(self, *args, input='', **more):
        env = {**os.environ, 'PATH': f"{self.root / 'bin'}:/usr/bin:/bin:/usr/sbin:/sbin", 'PAD': str(self.root), 'PIANO_HEALTHY_AFTER': '0',
               'PIANO_USERLAND_ROOT': str(self.mac), **more}
        done = subprocess.run(['sh', TOOL, *map(str, args)], input=input, env=env, capture_output=True, text=True)
        return done.returncode, done.stdout + done.stderr

    def publish(self, version, sums_text=None):
        data = (sums_text if sums_text is not None else f'stage {version}{WHOLE}').encode()
        old = make_package(self.store, version, self.key)
        blobs = {sha(d): d for d in (data, APPLY.encode())}
        for name, d in blobs.items():
            (self.store / 'blobs' / name).write_bytes(d)
        archive, apply = ({'sha256': sha(d), 'bytes': len(d)} for d in (data, APPLY.encode()))
        return make_package(self.store, version, self.key, userland={'archive': archive, 'apply': apply, 'stage': sha(data)},
                            system=old['system'])

    def linux(self):
        """One start of the maintenance system, as its session does it."""
        self.assertEqual((self.root / 'flag').read_text().strip(), '176')
        (self.root / 'flag').write_text('0')
        tablet = updater.Tablet(self.esp, self.mac / 'Volumes/Shared', self.boot, pad1_disk.ESP)

        class Quiet:
            def __init__(self, *a): pass
            def say(self, text=''): pass
            def progress(self, n): pass
            def choose(self, *a): raise AssertionError('the updater asks although macOS left a request')
        kept = {n: getattr(updater, n) for n in ('Screen', 'open_tablet', 'restart', 'join_wifi', 'stick')}
        updater.Screen, updater.open_tablet, updater.stick = Quiet, lambda: tablet, lambda: None
        updater.restart, updater.join_wifi = lambda: None, lambda config, screen: self.joined.append(config['wifi'])
        self.joined = []
        try:
            updater.session(self.public)
        finally:
            for name, value in kept.items():
                setattr(updater, name, value)

    def macos(self, entry=None):
        """One start of the menu's default entry (or ENTRY) up to the desktop; True when it restarts the tablet by itself."""
        menu = updater.Menu((self.esp / updater.MENU).read_text())
        (self.root / 'bootargs').write_text(menu.entry(entry or menu.default)['args'])
        (self.root / 'guard').write_text('82')
        before = self.restarts()
        self.assertEqual(self.tool('boot')[0], 0)
        self.assertEqual((self.root / 'guard').read_text().strip(), '0')
        while subprocess.run(['/usr/bin/pgrep', '-qf', 'piano-update.sh change']).returncode == 0:   # the part that runs on its own
            time.sleep(0.05)
        return self.restarts() > before

    def restarts(self):
        path = self.root / 'restarts'
        return len(path.read_text().splitlines()) if path.exists() else 0

    def installed(self):
        return (self.mac / 'private/var/piano/userland/SHA256SUMS').read_text().removesuffix(WHOLE)

    def update(self, version):
        self.publish(version)
        self.assertIn(f'available: {version}', self.tool('check')[1])
        code, said = self.tool('install')
        self.assertEqual(code, 0, said)
        self.linux()

    def test_update_confirm_and_back(self):
        self.assertFalse(self.macos())                          # installed from the Mac
        self.update('B')
        self.assertEqual(self.joined, [{'ssid': 'home "net"', 'psk': 'pass\\word 1', 'mac': '02:11:22:33:44:55'}])
        self.assertEqual(starts(self.esp), ('B', 'A'))
        self.assertTrue(self.macos())                           # the new kernel puts its userland in place and restarts once
        self.assertEqual(self.installed(), 'stage B')
        self.assertFalse((self.home / 'healthy').read_text().startswith('B'))
        self.assertFalse(self.macos())
        self.assertTrue((self.home / 'healthy').read_text().startswith('B '))
        self.assertIn('up to date: B', self.tool('check')[1])
        self.assertEqual(self.tool('status')[1], 'running: B\nlast update: done\n')
        pack = self.mac / 'private/var/piano/userland.prev/manifest.packs.tsv'
        pack.write_text('a driver only B trusts')
        self.assertEqual(self.tool('previous')[0], 0)
        self.linux()
        self.assertEqual(starts(self.esp), ('A', 'B'))
        self.assertTrue(self.macos())
        self.assertEqual(self.installed(), 'stage A')
        self.assertFalse((self.mac / 'private/var/piano/userland/manifest.packs.tsv').exists())
        self.assertFalse(self.macos())

    def test_a_version_that_hangs(self):
        self.macos()
        self.update('B')
        self.assertFalse(self.macos('macos-rollback'))          # B never got to a desktop: the boot guard starts A
        self.assertIn('B did not start', self.tool('status')[1])
        self.linux()
        self.assertEqual(starts(self.esp), ('A', None))
        self.assertFalse(self.macos())
        self.assertEqual(self.installed(), 'stage A')

    def test_a_version_that_hangs_after_its_userland(self):
        self.macos()
        self.update('B')
        self.assertTrue(self.macos())
        self.assertTrue(self.macos('macos-rollback'))           # A puts its own programs back, and restarts into the updater
        self.assertEqual(self.installed(), 'stage A')
        self.linux()
        self.assertEqual(starts(self.esp), ('A', None))
        self.assertFalse(self.macos())

    def test_a_userland_changed_on_shared_is_not_installed(self):
        self.macos()
        self.update('B')
        for name, data in (('apply-update.sh', 'touch "$PAD/owned"'), ('userland-update.tar', 'x')):
            good = (self.home / 'B' / name).read_bytes()
            (self.home / 'B' / name).write_text(data)
            self.assertFalse(self.macos())
            self.assertEqual(self.installed(), 'stage A')
            (self.home / 'B' / name).write_bytes(good)
        self.assertFalse((self.root / 'owned').exists())
        self.assertIn('could not be installed', self.tool('status')[1])
        self.assertTrue(self.macos())
        self.assertEqual(self.installed(), 'stage B')

    def test_the_programs_of_a_release_the_installer_put_in_place(self):
        self.macos()
        home = self.home / '0.3.0-1a2b3c4d'

        def left():
            home.mkdir()
            (home / 'userland-update.tar').write_text('stage R')
            (home / 'apply-update.sh').write_text(APPLY)
        left()
        self.assertFalse((home / 'package.json').exists())      # nothing here is signed: the boot line names the programs
        state = {'default': {'version': home.name, 'stage': sha(b'stage R')}}
        (self.home / 'state.json').write_text(json.dumps(state))
        args = f'data-persist=2 piano-version={home.name} piano-userland='

        def start(digest):
            (self.root / 'bootargs').write_text(args + digest)
            before = self.restarts()
            self.assertEqual(self.tool('boot')[0], 0)
            while subprocess.run(['/usr/bin/pgrep', '-qf', 'piano-update.sh change']).returncode == 0:
                time.sleep(0.05)
            return self.restarts() > before
        self.assertFalse(start(sha(b'another')))                # what is on Shared is not what the installer left
        self.assertEqual(self.installed(), 'stage A')
        self.assertTrue(start(sha(APPLY.encode())))
        self.assertEqual(self.installed(), 'stage R')
        self.assertFalse(start(sha(APPLY.encode())))
        self.assertFalse(home.exists())
        # A pack stays through restarts. The same version once more takes it out again, and only once.
        pack = self.mac / 'private/var/piano/userland/manifest.packs.tsv'
        pack.write_text('a pack')
        self.assertFalse(start(sha(APPLY.encode())))
        self.assertTrue(pack.exists())
        left()
        self.assertTrue(start(sha(APPLY.encode())))
        self.assertFalse(pack.exists())
        self.assertEqual(self.installed(), 'stage R')
        self.assertFalse(start(sha(APPLY.encode())))

    def test_nothing_to_do_and_no_way_to_ask(self):
        self.publish('B')
        (self.root / 'battery').write_text("Now drawing from 'Battery Power'\n -InternalBattery-0 (id=1)\t29%; discharging;")
        self.assertIn('29 %', self.tool('install')[1])
        (self.root / 'battery').write_text("Now drawing from 'Battery Power'\n -InternalBattery-0 (id=1)\t30%; discharging;")
        (self.root / 'old').touch()                             # a boot_a or kernel from before request 11
        self.assertIn('boot_a', self.tool('install')[1])
        self.assertFalse((self.home / 'request.json').exists())
        self.assertEqual(self.restarts(), 0)
        (self.root / 'old').unlink()
        self.assertEqual(self.tool('install', '--no-restart')[0], 0)
        self.assertEqual(self.restarts(), 0)

    def test_the_touch_driver_gets_the_panels_numbers_at_each_start(self):
        esp = self.mac / 'Volumes/ESP/EFI/UniXNU'
        esp.mkdir(parents=True)
        pen, got = self.mac / 'usr/local/bin/piano-pen', self.root / 'numbers'
        pen.parent.mkdir(parents=True)
        pen.write_text('#!/bin/sh\n[ -z "$(cat "$PAD/refuse" 2>/dev/null)" ] || { echo refused; exit 1; }\n'
                       'cp "$2" "$PAD/numbers"; cat "$PAD/guard" > "$PAD/guard-then"; echo "$2" > "$PAD/name"\n')
        pen.chmod(0o755)
        rc, said = self.tool('boot')
        self.assertEqual((rc, got.exists()), (0, False))             # an Android without them
        self.assertIn('no numbers of the touch panel', said)
        (esp / 'piano-touch.numbers').write_bytes(b'\x00made up')
        rc, said = self.tool('boot')
        self.assertEqual((rc, got.read_bytes()), (0, b'\x00made up'))
        self.assertIn('the touch driver has the numbers', said)
        self.assertNotIn('made up', said)
        (esp / 'piano-touch-pro.numbers').write_bytes(b'the other pen')          # then the Focus Pen Pro's, where the installer put them
        self.tool('boot')
        self.assertEqual(got.read_bytes(), b'the other pen')
        (esp / 'piano-touch-pro.numbers').unlink()
        self.assertEqual((self.root / 'guard-then').read_text().strip(), '0')    # the second start: the guard of the first was cleared
        (self.root / 'guard').write_text('82')
        self.tool('boot')
        self.assertEqual((self.root / 'guard-then').read_text().strip(), '82')   # handed over before the desktop is waited for
        self.assertFalse(Path((self.root / 'name').read_text().strip()).exists())
        got.unlink()
        self.assertEqual(self.tool('housekeeping', '--delayed')[0], 0)           # after a live update from a version without this step
        self.assertTrue(got.exists())
        (self.root / 'refuse').write_text('1')
        rc, said = self.tool('boot')
        self.assertEqual((rc, (self.root / 'guard').read_text().strip()), (0, '0'))
        self.assertIn('did not take the numbers of this tablet\'s panel: refused', said)
        pen.unlink()                                                             # the unit is off
        self.assertEqual(self.tool('boot')[0], 0)

    def boot_switch(self):
        """The boot menu's own count: cleared by the login session's job 30 s after the desktop, or by piano-update for a restart it knows of."""
        tool = self.mac / 'usr/local/bin/boot-switch'
        tool.parent.mkdir(parents=True, exist_ok=True)
        tool.write_text('#!/bin/sh\necho "$*" >> "$PAD/boot-switch"\n')
        tool.chmod(0o755)
        return lambda: (self.root / 'boot-switch').read_text().split('\n')[:-1] if (self.root / 'boot-switch').exists() else []

    def test_a_version_counts_as_started_half_a_minute_after_its_desktop(self):
        healthy, calls = self.home / 'healthy', self.boot_switch()
        sleep = self.root / 'bin/sleep'
        sleep.write_text(f'#!/bin/sh\necho "$1 $([ -e "{healthy}" ] && echo healthy)" >> "$PAD/waits"\n')
        sleep.chmod(0o755)
        healthy.unlink(missing_ok=True)
        self.assertEqual(self.tool('boot', PIANO_HEALTHY_AFTER='')[0], 0)
        self.assertIn('30 ', (self.root / 'waits').read_text().splitlines())
        self.assertTrue(healthy.exists())
        self.assertEqual(calls(), [])
        job = plistlib.loads((HERE.parents[1] / 'switch/org.unixnu.piano.boot-healthy.plist').read_bytes())
        self.assertEqual(job['ProgramArguments'], ['/bin/sh', '-c', 'sleep 30; exec /usr/local/bin/boot-switch clear-attempts'])

    def test_a_restart_within_that_half_minute_is_no_failed_start(self):
        calls = self.boot_switch()
        env = {**os.environ, 'PATH': f"{self.root / 'bin'}:/usr/bin:/bin:/usr/sbin:/sbin", 'PAD': str(self.root),
               'PIANO_HEALTHY_AFTER': '20', 'PIANO_USERLAND_ROOT': str(self.mac)}
        job = subprocess.Popen(['sh', TOOL, 'boot'], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(job.kill)
        for _ in range(200):
            if (self.root / 'guard').read_text().strip() == '0': break
            time.sleep(0.05)
        time.sleep(0.3)
        job.terminate()       # launchd, at a restart that macOS was asked for
        self.assertEqual(job.wait(5), 0)
        self.assertEqual(calls(), ['clear-attempts'])

    def test_the_storage_driver_hears_at_each_start_whether_hyperos_charges_a_tablet_that_is_off(self):
        esp, charge = self.mac / 'Volumes/ESP/EFI/UniXNU', self.root / 'charge'
        esp.mkdir(parents=True)
        (esp / 'off-charge').write_text('123456789\n')
        self.assertNotIn('charging while switched off', self.tool('boot')[1])    # a driver without it
        self.assertFalse(charge.exists())

        def start(text):
            (esp / 'off-charge').write_bytes(text) if text is not None else (esp / 'off-charge').unlink()
            charge.write_text('77')
            rc, said = self.tool('boot')
            self.assertEqual(rc, 0)
            return charge.read_text().strip(), said
        number, said = start(b'123456789\n')
        self.assertEqual(number, '123456789')
        self.assertIn("with HyperOS's charging picture", said)
        for text in (b'0\n', b'', b'1 2\n', b'-5\n', b'0x10\n', b'12345678901\n', b'\xff\x00\n', None):
            number, said = start(text)
            self.assertEqual(number, '0', text)
            self.assertIn('a charger starts macOS', said)
        own = self.mac / 'private/var/piano/start-on-charger'                    # the user's own no
        own.touch()
        self.assertEqual(start(b'123456789\n')[0], '0')
        own.unlink()
        (self.root / 'refuse').touch()
        number, said = start(b'123456789\n')
        self.assertEqual(number, '77')
        self.assertIn('the storage driver refused it', said)

    def test_the_dynamic_island_is_a_word_of_the_boot_menus_macos_entry(self):
        menu = self.mac / 'Volumes/ESP/EFI/UniXNU/unixnu.toml'
        menu.parent.mkdir(parents=True)
        (self.root / 'bin/pgrep').write_text('#!/bin/sh\n[ -e "$PAD/staging" ]\n')
        menu.write_text(fixture.MENU)
        product = self.root / 'product'                                     # /product of this start's device tree
        product.write_text('      "artwork-device-subtype" = <00000000>\n')
        ioreg = self.root / 'bin/ioreg'
        ioreg.write_text('#!/bin/sh\n[ "$*" = "-p IODeviceTree -r -n product -d 1" ] && cat "$PAD/product"\n')
        ioreg.chmod(0o755)
        self.assertEqual(self.tool('island'), (0, 'the Dynamic Island is off\n'))
        written = menu.stat().st_ino, menu.stat().st_mtime_ns
        self.assertEqual(self.tool('island', 'off'), (0, 'the Dynamic Island is off\n'))
        self.assertEqual((menu.stat().st_ino, menu.stat().st_mtime_ns), written)    # nothing to change: not written
        self.assertEqual(self.tool('island', 'on'), (0, 'the Dynamic Island is off; on from the next restart on\n'))
        args = 'args = "data-persist=2 piano-boot-guard=180'
        self.assertEqual(menu.read_text(), fixture.MENU.replace(args, args + ' piano-island=1'))    # one word of one entry, byte for byte
        self.assertFalse(menu.with_name('unixnu.toml.new').exists())
        self.assertEqual(self.tool('island', 'on')[0], 0)                   # once is enough
        self.assertEqual(menu.read_text().count('piano-island'), 1)
        # A kernel collection that does not know the word: what this start has is the device tree's word, not the boot line's.
        (self.root / 'bootargs').write_text('data-persist=2 piano-boot-guard=180 piano-island=1')
        self.assertEqual(self.tool('island'), (0, 'the Dynamic Island is off; on from the next restart on\n'))
        product.write_text('      "artwork-device-subtype" = <c2070000>\n      "partially-occluded-display" = <01000000>\n')
        self.assertEqual(self.tool('island'), (0, 'the Dynamic Island is on\n'))
        self.assertEqual(self.tool('island', 'off'), (0, 'the Dynamic Island is on; off from the next restart on\n'))
        self.assertEqual(menu.read_text(), fixture.MENU)

        # The "off" of before W-584 is no word of today's: off takes it out, on replaces it.
        before = fixture.MENU.replace(args, args + ' piano-island=0')
        for choice, after in (('off', fixture.MENU), ('on', fixture.MENU.replace(args, args + ' piano-island=1'))):
            menu.write_text(before)
            self.assertEqual(self.tool('island'), (0, 'the Dynamic Island is on; off from the next restart on\n'))
            self.assertEqual(self.tool('island', choice)[0], 0)
            self.assertEqual(menu.read_text(), after)

        # Another system starts by itself: macOS's entry all the same.
        other = fixture.MENU.replace('default = "macos-27.3"', 'default = "ubuntu"').replace('id = "macos-27.3"\n', 'id = "macos"\n')
        menu.write_text(other)
        self.assertEqual(self.tool('island', 'on')[0], 0)
        self.assertEqual(menu.read_text(), other.replace(args, args + ' piano-island=1'))

        # What it cannot change safely stays as it is.
        full = args + ' ' + 'x' * (1008 - len('data-persist=2 piano-boot-guard=180') - 1 - len(' piano-island=1') + 1)
        for text, why in ((fixture.MENU.replace(args, full), 'no room'), (fixture.MENU.replace(args, args + r' a=\"b\"'), 'cannot be read'),
                          (fixture.MENU.replace('default = "macos-27.3"', 'default = "ubuntu"'), 'cannot be read'),
                          (fixture.MENU.replace(args + '"', 'args = ""'), 'cannot be read')):
            self.assertNotEqual(text, fixture.MENU)
            menu.write_text(text)
            rc, said = self.tool('island', 'on')
            self.assertEqual((rc, menu.read_text()), (1, text), said)
            self.assertIn(why, said)
        menu.write_text(fixture.MENU.replace(args, full[:-1]))
        self.assertEqual(self.tool('island', 'on')[0], 0)                  # exactly full
        menu.write_text(fixture.MENU)
        (self.root / 'staging').touch()                                     # an update is being prepared, from a copy of the menu
        rc, said = self.tool('island', 'on')
        self.assertEqual((rc, menu.read_text()), (1, fixture.MENU))
        self.assertIn('try again', said)
        self.assertEqual(self.tool('island', 'maybe')[0], 1)

    def test_early_boot_apply_skips_second_restart_unless_metal_bundle_changed(self):
        pgrep = self.root / 'bin/pgrep'
        pgrep.write_text(
            f'#!/bin/sh\n[ "$2" = "{SESSION}" ] || kill $PPID\n'
            'cp "$PIANO_USERLAND_ROOT/private/var/piano/userland/SHA256SUMS" "$PAD/stage-at-session"\n'
        )
        pgrep.chmod(0o755)

        def sums(metal_tag, app_tag):
            return (
                f'{sha(app_tag.encode())}  manifest.tsv\n'
                f'{sha(metal_tag.encode())}  files/gpu-nativeadrenometal6/NativeAdrenoMetal\n'
                f'{sha(b"helper-v1")}  files/piano-helper/PianoHelper\n'
                f'{sha(app_tag.encode())}  files/piano-monitor/PianoMonitor\n'
            )

        stage_a = sums('metal-v1', 'apps-v1')
        stage_b = sums('metal-v1', 'apps-v2')
        stage_c = sums('metal-v2', 'apps-v3')
        self.stage(stage_a)
        self.assertFalse(self.macos())

        # Case B: Metal bundle and @startup jobs unchanged -> applied BEFORE PianoHelper session, NO second restart!
        self.publish('B', sums_text=stage_b)
        self.assertEqual(self.tool('install')[0], 0)
        self.linux()
        (self.root / 'stage-at-session').unlink(missing_ok=True)
        self.assertFalse(self.macos())
        self.assertEqual(self.installed(), stage_b)
        self.assertEqual((self.root / 'stage-at-session').read_text(), stage_b)
        self.assertTrue((self.home / 'healthy').read_text().startswith('B '))
        self.assertFalse((self.home / 'B').exists())
        self.assertEqual(self.tool('status')[1], 'running: B\nlast update: done\n')

        # Case A: Metal bundle changed -> applied early BEFORE PianoHelper session, restarts once before marking healthy.
        self.publish('C', sums_text=stage_c)
        self.assertEqual(self.tool('install')[0], 0)
        self.linux()
        (self.root / 'stage-at-session').unlink(missing_ok=True)
        self.assertTrue(self.macos())
        self.assertEqual(self.installed(), stage_c)
        self.assertFalse((self.root / 'stage-at-session').exists())
        self.assertFalse((self.home / 'healthy').read_text().startswith('C '))
        self.assertFalse(self.macos())
        self.assertTrue((self.home / 'healthy').read_text().startswith('C '))

    def test_a_driver_completed_under_the_desktop_gets_one_more_start(self):
        """install.sh --boot names the start in which it had to complete a driver (W-563)."""
        self.publish('B')
        self.assertEqual(self.tool('install')[0], 0)
        self.linux()
        self.assertTrue(self.macos())
        mark = self.mac / 'private/var/db/piano-userland/driver-restart'
        mark.write_text('')
        self.assertFalse(self.macos())                                  # no name on either side is no match
        (self.root / 'session').write_text('START-2\n')
        mark.write_text('START-1\n')
        self.assertFalse(self.macos())                                  # of an earlier start
        mark.write_text('START-2\n')
        self.assertTrue(self.macos())
        self.assertTrue((self.home / 'healthy').read_text().startswith('B '))
        self.assertFalse(self.macos())                                  # once for each userland, whatever install.sh says

    def kit(self, version, program):
        """A small kit with the real install.sh and the real apply-update.sh, as a release leaves it for macOS's first start."""
        made = self.root / 'kits' / version
        stage = made / 'userland'
        (stage / 'files/fixture').mkdir(parents=True)
        (stage / 'files/fixture/fixture').write_text(program)
        shutil.copyfile(USERLAND / 'install.sh', stage / 'install.sh')
        (stage / 'manifest.tsv').write_text('\t'.join(('fixture', 'file', '1', '0755', 'root', 'wheel', sha(program.encode()),
                                                       'files/fixture/fixture', '/usr/local/bin/fixture', '-')) + '\n')
        (stage / 'SHA256SUMS').write_text(''.join(f'{sha((stage / name).read_bytes())}  {name}\n'
                                                  for name in ('files/fixture/fixture', 'install.sh', 'manifest.tsv')))
        with tarfile.open(made / 'userland-update.tar', 'w') as tar:
            tar.add(stage, 'userland')
        (made / 'apply-update.sh').write_text(userland_stage.APPLY.format(
            staging='/private/var/piano/userland', tar_sha=sha((made / 'userland-update.tar').read_bytes())))
        return made

    def boot_job(self):
        """install.sh --boot, which PianoHelper runs at each start."""
        env = {**os.environ, 'PATH': f"{self.root / 'bin'}:/usr/bin:/bin:/usr/sbin:/sbin", 'PAD': str(self.root), 'PIANO_HEALTHY_AFTER': '0',
               'PIANO_USERLAND_ROOT': str(self.mac), 'PIANO_USERLAND_NOCHOWN': '1'}
        return subprocess.run(['sh', self.piano / 'userland/install.sh', '--boot'], env=env, capture_output=True).returncode

    def start(self, made, archive=True, lock=0, then='', **more):
        """A start into the kernel of kit MADE, while another installer has the install lock for LOCK seconds more and does THEN last.
        LOCK 'cleared': until this start clears the boot guard, which is after its try for the lock, however slow the machine is. A start
        that waits for the lock instead gets it after 120 s (the slowest of these tests took 61 s on GitHub's machines), guard not cleared."""
        home = self.home / made.name
        if archive:
            home.mkdir(exist_ok=True)
            for name in ('userland-update.tar', 'apply-update.sh'):
                shutil.copyfile(made / name, home / name)
        default = {'version': made.name, 'stage': sha((made / 'userland/SHA256SUMS').read_bytes())}
        state = self.home / 'state.json'
        if not state.exists() or json.loads(state.read_text())['default'] != default:
            state.write_text(json.dumps({'default': default, 'result': {'ok': True, 'text': ''}}))
        (self.root / 'bootargs').write_text(f"piano-version={made.name} piano-userland={sha((made / 'apply-update.sh').read_bytes())}")
        for name, text in {'lockf': 'exec /usr/bin/lockf "$@"', 'launchctl': 'exit 113'}.items():
            (self.root / 'bin' / name).write_text('#!/bin/sh\n' + text + '\n')
            (self.root / 'bin' / name).chmod(0o755)
        (self.root / 'guard').write_text('82')                          # the firmware arms it for each start
        job = None
        if lock:
            wait = f'sleep {lock}' if lock != 'cleared' else \
                f'n=0; until [ "$(cat "{self.root}/guard")" = 0 ] || [ $n = 2400 ]; do sleep 0.05; n=$((n + 1)); done'
            held = self.root / 'held'
            held.unlink(missing_ok=True)
            job = subprocess.Popen(['/usr/bin/lockf', '-k', self.db / 'install.lock', 'sh', '-c', f'touch "{held}"; {wait}; {then}'])
            while not held.exists():
                time.sleep(0.02)
        code, said = self.tool('boot', PIANO_USERLAND_NOCHOWN='1', **more)
        if job:
            job.wait()
        self.assertEqual(code, 0, said)
        return said

    def programs(self, made):
        """The installed stage and the installed file are both kit MADE's."""
        self.assertEqual((self.piano / 'userland/SHA256SUMS').read_bytes(), (made / 'userland/SHA256SUMS').read_bytes())
        self.assertEqual((self.mac / 'usr/local/bin/fixture').read_bytes(), (made / 'userland/files/fixture/fixture').read_bytes())

    def text(self):
        return self.tool('status')[1].split('last update: ')[1].strip()

    @property
    def piano(self):
        return self.mac / 'private/var/piano'

    @property
    def db(self):
        return self.mac / 'private/var/db/piano-userland'

    def test_back_to_the_version_before_while_the_boot_job_still_installs(self):
        """W-586: at each start install.sh --boot has the install lock just when piano-update wants it."""
        a, b = self.kit('1.3.8-aaaaaaaa', 'A'), self.kit('1.3.8-bbbbbbbb', 'B')
        self.start(a)
        self.programs(a)
        self.start(b, lock=1)
        self.programs(b)
        self.start(a, lock=1)                                           # A -> B -> A
        self.programs(a)
        self.assertEqual(self.text(), 'done')
        self.assertFalse((self.home / a.name).exists())                 # 70 MB of the boot partition
        self.start(b, archive=False, lock=1)                            # `previous` and the boot guard: nothing but userland.prev
        self.programs(b)
        self.assertEqual(self.text(), 'done')
        self.assertIn('--live done: ok', (self.db / 'live.log').read_text())
        self.assertEqual((self.piano / 'userland.prev/SHA256SUMS').read_bytes(), (a / 'userland/SHA256SUMS').read_bytes())

    def test_a_way_back_that_was_cut_goes_on_at_the_next_start(self):
        a, b = self.kit('A', 'A'), self.kit('B', 'B')
        self.start(a)
        self.start(b)
        (self.piano / 'userland').rename(self.piano / 'userland.bad')   # the power went between two renames: there is no stage
        self.start(a, archive=False)
        self.programs(a)
        self.assertEqual(self.text(), 'done')

    def test_a_damaged_stage_before_this_one(self):
        a, b = self.kit('A', 'A'), self.kit('B', 'B')
        self.start(a)
        self.start(b)
        (self.piano / 'userland.prev/files/fixture/fixture').write_text('torn')
        self.start(a, archive=False)
        self.programs(b)                                                # nothing half installed
        for text in (self.text(), (self.db / 'live.log').read_text()):
            self.assertIn('userland.prev is damaged', text)
        self.assertFalse((self.home / a.name).exists())
        self.start(a)                                                   # the archive is whole
        self.programs(a)
        self.assertEqual(self.text(), 'done')

    def test_a_failed_live_installation_says_why(self):
        a, b = self.kit('A', 'A'), self.kit('B', 'B')
        self.start(a)
        self.start(b)
        said = self.start(a, archive=False, lock='cleared', PIANO_USERLAND_LOCK_WAIT='0')
        self.assertIn('another install', said)
        for text in (self.text(), (self.db / 'live.log').read_text()):
            self.assertIn('another install', text)
        self.start(a, archive=False)                                    # the next start
        self.assertEqual(self.text(), 'done')

        (self.home / 'B').mkdir()                                       # an archive that is not what the boot line names
        for name in ('userland-update.tar', 'apply-update.sh'):
            (self.home / 'B' / name).write_text('x')
        (self.piano / 'userland.prev/SHA256SUMS').write_text('another stage')
        self.start(b, archive=False)
        for text in (self.text(), (self.db / 'live.log').read_text()):
            self.assertIn('not what this version names', text)

        local = self.mac / 'usr/local/bin'                              # the stage is in place, one of its files cannot be
        local.rename(local.with_name('kept'))
        local.symlink_to('kept')
        self.start(b)
        self.assertEqual((self.piano / 'userland/SHA256SUMS').read_bytes(), (b / 'userland/SHA256SUMS').read_bytes())
        self.assertIn('/usr/local/bin/fixture: symbolic link in destination directory', self.text())
        self.assertEqual(self.boot_job(), 1)                            # the next start cannot do it either
        self.start(b, archive=False)
        self.assertIn('/usr/local/bin/fixture: symbolic link in destination directory', self.text())
        local.unlink()
        local.with_name('kept').rename(local)
        self.assertEqual(self.boot_job(), 0)                            # now it can
        self.start(b, archive=False)
        self.assertEqual(self.text(), 'done')

    def test_a_boot_job_that_hangs_with_the_lock_does_not_stop_the_start(self):
        a, b = self.kit('A', 'A'), self.kit('B', 'B')
        self.start(a)
        self.start(b)
        self.start(a, archive=False, lock='cleared', then=f'cp "{self.root}/guard" "{self.root}/guard-then"', PIANO_USERLAND_LOCK_WAIT='0')
        self.assertEqual((self.root / 'guard-then').read_text().strip(), '0')       # cleared while the lock was still held
        self.assertIn('another install', self.text())

    def test_the_ok_of_an_earlier_installer_is_not_ours(self):
        a, b = self.kit('A', 'A'), self.kit('B', 'B')
        self.start(a)
        self.start(b)
        local = self.mac / 'usr/local/bin'
        local.rename(local.with_name('kept'))
        local.symlink_to('kept')
        log = self.db / 'live.log'                                      # it ends after change has emptied the log
        self.start(a, archive=False, lock=0.1, then=f'while [ -s "{log}" ]; do sleep 0.05; done; sleep 1; '
                   f'{{ printf "%04000d\\n" 0; echo "piano-userland: --live done: ok"; }} >> "{log}"')
        self.assertIn('/usr/local/bin/fixture: symbolic link in destination directory', self.text())
        self.assertNotIn('--live done: ok', log.read_text())


class Serve(Round):
    test_back_to_the_version_before_while_the_boot_job_still_installs = test_a_way_back_that_was_cut_goes_on_at_the_next_start = None
    test_a_damaged_stage_before_this_one = test_a_failed_live_installation_says_why = None
    test_a_boot_job_that_hangs_with_the_lock_does_not_stop_the_start = test_the_ok_of_an_earlier_installer_is_not_ours = None
    test_update_confirm_and_back = test_a_version_that_hangs = test_a_version_that_hangs_after_its_userland = None
    test_a_userland_changed_on_shared_is_not_installed = test_nothing_to_do_and_no_way_to_ask = None
    test_the_programs_of_a_release_the_installer_put_in_place = None
    test_early_boot_apply_skips_second_restart_unless_metal_bundle_changed = None
    test_a_driver_completed_under_the_desktop_gets_one_more_start = None

    def get(self, path):
        with socket.create_connection(self.server.server_address) as s:
            s.sendall(f'GET {path} HTTP/1.0\r\n\r\n'.encode())
            return int(s.recv(4096).split()[1])

    def test_only_packages_under_the_token(self):
        self.publish('B')
        token = self.server.token
        self.assertEqual(self.get(f'/{token}/pad1/package.json'), 200)
        for path in ('/', f'/{token}/', f'/{token}/token', f'/{token}/../key.pem', f'/{token}/pad1/../token', '/wrong/pad1/package.json',
                     '/pad1/package.json', f'/{token}/blobs/'):
            self.assertEqual(self.get(path), 404, path)

    def test_private_addresses_only(self):
        local = self.server.RequestHandlerClass.do_GET.__globals__['local']
        for address in ('10.20.30.40', '172.20.30.40', '169.254.3.4', 'fe80::1', '::ffff:10.20.30.40'):
            self.assertTrue(local(address), address)
        for address in ('8.8.8.8', '2606:4700::1111', '::ffff:8.8.8.8'):
            self.assertFalse(local(address), address)


if __name__ == '__main__':
    unittest.main()
