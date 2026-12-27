#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang
"""Host test of maint-session.py over the installer's serial port. The caller is maint-session.py itself; the tablet is the real
tooling/installer/maintenance/installer-channel, tooling/installer/server and tooling/persist/tablet.sh on files, behind a relay
between two pseudo-terminals that splits reads, loses bytes and pulls the cable. No real port, network or tablet is used."""
import contextlib
import hashlib
import importlib.util
import io
import os
import pty
import random
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import tty
import types
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
SCRATCH = tempfile.mkdtemp(prefix='serial-session-')
for name in [n for n in os.environ if n.startswith('PIANO_')]:
    del os.environ[name]
os.environ.update(HOME=SCRATCH, PIANO_PERSIST_OUT=f'{SCRATCH}/out', PIANO_JOB_POLL='0.05')
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('maint', HERE / 'maint-session.py')
maint = importlib.util.module_from_spec(spec)
spec.loader.exec_module(maint)
transport = maint.transport

SERIAL, OTHER = '0a0b00c3', '0c0d0093'
B = maint.B
PIECE = 16 * B          # the size of a piece in these tests
INIT_BOOT = random.Random(1).randbytes(3 * PIECE + 5 * B) + bytes(2 * PIECE) + random.Random(2).randbytes(PIECE // 2 - B)


def tearDownModule():
    shutil.rmtree(SCRATCH)


class Tablet:
    """The maintenance environment as files under ROOT, its serial port at the far end of a relay."""

    def __init__(self, root, serial=SERIAL, disks=('sda', 'sde')):
        self.root, self.serial, self.log = root, serial, root / 'commands'
        for name in ('bin', 'run/pp', 'run/piano-maint', 'dev', 'proc/sys/vm'):
            (root / name).mkdir(parents=True)
        self.log.touch()
        (root / 'proc/cmdline').write_text(f'piano.diag=maintenance androidboot.serialno={serial}\n')
        (root / 'proc/mounts').write_text('proc /proc proc rw 0 0\n')
        self.disks(*disks)
        R = str(root)
        paths = ' '.join(f"-e 's#{a}#{b}#g'" for a, b in [('/proc/sys/', '@/')] + [(p, R + p) for p in (
            '/run/', '/dev/', '/sys/', '/proc/')] + [('@/', f'{R}/proc/sys/'), (f'{R}/dev/null', '/dev/null')])
        self.tool('sh', f'case "$1" in */tablet.sh) t=$(mktemp {R}/tablet.XXXXXX); sed {paths} "$1" >"$t"; shift; '
                        'exec /bin/sh "$t" "$@" ;; esac; exec /bin/sh "$@"')
        self.tool('on-tablet', f'printf "%s\\n" "$1" >>{self.log}; exec /bin/sh -c "$(printf "%s\\n" "$1" | sed {paths})"')
        self.tool('blockdev', f'[ "$1" = --getsize64 ] && exec wc -c <"$2"')
        self.tool('piano-maint', f'echo "piano-maint $*" >>{self.log}')
        self.tool('reboot-bootloader', f'echo reboot-bootloader >>{self.log}')
        self.tool('setsid', 'exec "$@"')
        self.tool('sync', ':')
        if not shutil.which('sha256sum'):
            self.tool('sha256sum', 'exec shasum -a 256 "$@"')
        installer = maint.INSTALLER
        path = f'PATH={R}/bin:/usr/sbin:/usr/bin:/sbin:/bin'
        self.tool('installer-server', (installer / 'server').read_text().replace('PATH=/usr/sbin:/usr/bin:/bin', path)
                  .replace('/bin/sh -c "$command"', 'on-tablet "$command"').replace('/run/', f'{R}/run/'))
        channel = (installer / 'maintenance/installer-channel').read_text()
        (root / 'channel').write_text(channel.replace('PATH=/usr/sbin:/usr/bin:/bin', path).replace('/sys/', f'{R}/sys/')
                                      .replace('/dev/ttyGS0', f'{R}/dev/ttyGS0')
                                      .replace('sleep 1', f'sleep 0.05; kill -0 {os.getpid()} || exit'))   # ends with a test that was killed
        self.damage, self.cut_after, self.passed, self.link = {}, None, 0, None
        self.plug()
        # A child of /init, not a session's leader: the port never becomes its controlling terminal.
        self.process = subprocess.Popen(['/bin/sh', str(root / 'channel')], process_group=0,
                                        env={'PATH': '/usr/bin:/bin', 'PIANO_PATH': path[5:]}, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def tool(self, name, text):
        path = self.root / 'bin' / name
        path.write_text(text if text.startswith('#!') else f'#!/bin/sh\n{text}\n')
        path.chmod(0o755)

    def disks(self, lun0, boot):
        """LUN 0 and the boot partitions' unit under the sd names they got, with a third unit's in between."""
        shutil.rmtree(self.root / 'sys', ignore_errors=True)
        kept = {p.name: p.read_bytes() for p in self.root.glob('store/*')}
        (self.root / 'store').mkdir(exist_ok=True)
        for path in self.root.glob('dev/sd*'):
            path.unlink()
        units = {lun0: (0, [(33, 'super', 8), (35, 'linux_rootfs', 16)]), 'sdc': (1, [(1, 'xbl_a', 8)]),
                 boot: (4, [(12, 'boot_a', 32), (13, 'boot_b', 32), (20, 'init_boot_a', len(INIT_BOOT) // B), (30, 'vendor_boot_a', 32)])}
        for disk, (lun, parts) in units.items():
            hba = self.root / f'sys/devices/1d84000.ufshc/0:0:0:{lun}'
            hba.mkdir(parents=True)
            node = self.root / 'sys/block' / disk
            (node / 'queue').mkdir(parents=True)
            (node / 'device').symlink_to(hba)
            (node / 'queue/logical_block_size').write_text('4096\n')
            for number, name, blocks in [(None, f'lun{lun}', 64)] + parts:
                data = kept.get(name) or (INIT_BOOT if name == 'init_boot_a' else name.encode().ljust(B, b'.') * blocks)
                (self.root / 'store' / name).write_bytes(data)
                (self.root / f'dev/{disk}{number or ""}').symlink_to(self.root / 'store' / name)
                entry = self.root / f'sys/class/block/{disk}{number or ""}'
                entry.mkdir(parents=True)
                (entry / 'uevent').write_text(f'DEVNAME={disk}{number or ""}\n' + (f'PARTNAME={name}\n' if number else ''))
                if number:
                    (entry / 'partition').write_text(f'{number}\n')
                    (entry / 'start').write_text(f'{number * 800}\n')
                    (entry / 'size').write_text(f'{len(data) // 512}\n')

    def plug(self):
        """A new enumeration: new nodes at both ends."""
        self.host, host = pty.openpty()
        self.far, far = pty.openpty()
        tty.setraw(host)
        self.port = os.ttyname(host)
        link = self.root / 'dev/ttyGS0.new'
        link.symlink_to(os.ttyname(far))
        os.replace(link, self.root / 'dev/ttyGS0')
        self.slaves = host, far
        self.link = threading.Thread(target=self.relay, daemon=True)
        self.link.start()

    def relay(self):
        """Bytes both ways in pieces of odd sizes. DAMAGE {offset: count} loses bytes of the tablet's; CUT_AFTER pulls the cable."""
        sizes = random.Random(3)
        host, far = self.host, self.far
        while True:
            try:
                ready = select.select([host, far], [], [], 0.05)[0]
                if self.host != host:
                    return
                for fd in ready:
                    data = os.read(fd, sizes.choice((1, 7, 61, 509, 1021)))
                    if fd == host:
                        os.write(far, data)
                        continue
                    at, self.passed = self.passed, self.passed + len(data)
                    if self.cut_after is not None and self.passed >= self.cut_after:
                        self.cut_after = None
                        self.unplug()
                        return
                    for offset in [o for o in self.damage if o < self.passed]:
                        lost = self.damage.pop(offset)
                        data = data[:max(0, offset - at)] + data[max(0, offset - at) + lost:]
                    os.write(host, data)
            except (OSError, ValueError):
                return

    def unplug(self):
        self.host, fds = None, (self.host, self.far, *self.slaves)
        for fd in fds:
            os.close(fd)

    def commands(self):
        return self.log.read_text().splitlines()

    def end(self):
        with contextlib.suppress(ProcessLookupError):
            os.killpg(self.process.pid, signal.SIGKILL)
        self.process.wait()
        if self.host is not None:
            self.unplug()
        self.link.join(5)


class SerialSession(unittest.TestCase):
    def setUp(self):
        # The workspace and the backup disk have spaces in their names, and no file system here makes a hard link.
        self.work = Path(tempfile.mkdtemp(prefix='work space ', dir=SCRATCH))
        (self.work / 'back up').mkdir()
        self.tablets, self.output = [], io.StringIO()
        for target, value in ((maint, dict(OUT=self.work / 'out put', PIECE_TRIES=3,
                                                INIT_BOOT_PARTITION_BYTES=len(INIT_BOOT))), (transport, dict(CHUNK=PIECE))):
            for name, new in value.items():
                self.patch(target, name, new)
        self.patch(os, 'link', mock.Mock(side_effect=OSError('no hard links')))
        self.patch(maint.socket, 'create_server', mock.Mock(side_effect=AssertionError('the network')))
        self.patch(maint.socket, 'create_connection', mock.Mock(side_effect=AssertionError('the network')))
        self.patch(maint, 'MAINT_SHELL', self.work / 'no network shell')
        self.patch(maint, 'localnet_preflight', mock.Mock())
        self.ports = self.patch(transport, 'installer_ports', mock.Mock(side_effect=lambda serial: [
            t.port for t in self.tablets if t.host is not None and f'piano-{t.serial}' == serial]))
        redirect = contextlib.redirect_stdout(self.output)
        redirect.__enter__()
        self.addCleanup(redirect.__exit__, None, None, None)

    def patch(self, target, name, value):
        patcher = mock.patch.object(target, name, value)
        self.addCleanup(patcher.stop)
        return patcher.start()

    def tablet(self, **options):
        tablet = Tablet(Path(tempfile.mkdtemp(prefix='tablet-', dir=SCRATCH)), **options)
        self.addCleanup(tablet.end)
        self.tablets.append(tablet)
        return tablet

    def session(self, **options):
        args = types.SimpleNamespace(dry_run=False, session=self.work / 'session dir', serial=SERIAL, new_backup=False, esp='none.img',
                                     port=None, maint_fast_io=None, http_port=0, nc_port=0, boot_image='none.img')
        vars(args).update(options)
        with mock.patch.dict(os.environ, PIANO_BACKUP_DIR=str(self.work / 'back up')):
            session = maint.Session(args)
        self.addCleanup(session.close_port)
        return session

    def attached(self, tablet=None, **options):
        tablet = tablet or self.tablet()
        session = self.session(**options)
        maint.maint_attach(session)
        return tablet, session

    def test_boot_session_backup_and_restore_without_the_network(self):
        # The image is up a while after `fastboot boot` returns; its disks have other names than the last session's.
        session = self.session()
        session.save(nodes={'lun0': 'sda', 'boot_a': 'sde12', 'init_boot_a': 'sde20'})
        booted = []

        def fastboot(*argv, **_):
            if argv[0] == 'boot':
                booted.append(threading.Timer(0.5, lambda: self.tablet(disks=('sdf', 'sdb'))))
                booted[0].start()
            return ''
        with mock.patch.object(session, 'fastboot', fastboot), mock.patch.object(session, 'wait', return_value=True), \
                mock.patch.object(maint, 'abl_check'), \
                mock.patch.object(maint, 'prepared_maint_record', return_value=(self.work / 'image', {'cmdline': 'x'})):
            maint.maint_boot(session)
        tablet = self.tablets[0]
        self.assertEqual({k: session.nodes[k] for k in ('lun0', 'boot_a', 'init_boot_a', 'rootfs')},
                         {'lun0': 'sdf', 'boot_a': 'sdb12', 'init_boot_a': 'sdb20', 'rootfs': 'sdf35'})
        self.assertEqual((tablet.root / 'run/pp/tablet.sh').read_bytes(), maint.TABLET_SH.read_bytes())
        node = session.nodes['init_boot_a']
        session.backup('init_boot_a', node, 0, len(INIT_BOOT) // B, B, 'a partition')
        folder, _ = session.nas()
        for copy in (folder / 'init_boot_a.img', session.dir / 'init_boot_a.img'):
            self.assertEqual(copy.read_bytes(), INIT_BOOT)
        # one command a piece
        self.assertEqual(sum(c.startswith(f'dd if=/dev/{node} ') for c in tablet.commands()), -(-len(INIT_BOOT) // PIECE))
        # a region inside a partition, not at a piece's border
        part = session.dir / 'part'
        self.assertEqual(session.receive(node, 5, 21, B, [part]), (21 * B, hashlib.sha256(INIT_BOOT[5 * B:26 * B]).hexdigest()))
        (tablet.root / 'store/init_boot_a').write_bytes(bytes(len(INIT_BOOT)))
        session.restore('init_boot_a', node, 0, B)
        self.assertEqual((tablet.root / 'store/init_boot_a').read_bytes(), INIT_BOOT)
        maint.localnet_preflight.assert_not_called()
        # the next process finds the environment by what this one recorded, on the same server
        session.close_port()
        again = self.session()
        self.assertEqual(again.region_sha(node, 0, len(INIT_BOOT) // B), hashlib.sha256(INIT_BOOT).hexdigest())
        with mock.patch.object(again, 'wait', return_value=True):
            maint.maint_exit(again)
        self.assertFalse(again.over_serial())
        deadline = time.monotonic() + 20
        while 'reboot-bootloader' not in tablet.commands() and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertIn('reboot-bootloader', tablet.commands())
        # a bulk stream is the first thing to ask for the network
        again.save(maintenance={'channel': 'serial'})
        again.env['PIANO_MAINT_HOST'] = '127.0.0.1'
        for _ in range(2):
            with self.assertRaisesRegex(AssertionError, 'the network'):
                again.receive(node, 0, 1, B, [part], bulk=True)
        maint.localnet_preflight.assert_called_once_with(again)

    def test_a_host_that_may_not_use_the_port_stops_before_the_tablet_boots(self):
        session = self.session()
        record = (self.work / 'image', {'cmdline': 'x'})
        with mock.patch.object(session, 'fastboot') as fastboot, mock.patch.object(session, 'wait', return_value=True), \
                mock.patch.object(maint, 'abl_check'), mock.patch.object(maint, 'prepared_maint_record', return_value=record), \
                mock.patch.object(transport, 'preflight', side_effect=PermissionError(transport.ACCESS_HELP)), \
                self.assertRaisesRegex(maint.Stop, 'Install the udev rule once'):
            maint.maint_boot(session)
        fastboot.assert_not_called()

    def test_only_a_damaged_piece_is_read_again(self):
        tablet, session = self.attached()
        node = session.nodes['init_boot_a']
        # Lose bytes in the second and third piece: a reply of random bytes is about 4/3 of the piece.
        tablet.damage = {tablet.passed + int(PIECE * 1.34 * 1.5): 3, tablet.passed + int(PIECE * 1.34 * 3.5): 1}
        out = session.dir / 'copy'
        n, sha = session.receive(node, 0, len(INIT_BOOT) // B, B, [out])
        self.assertEqual((out.read_bytes(), sha), (INIT_BOOT, hashlib.sha256(INIT_BOOT).hexdigest()))
        self.assertEqual(tablet.damage, {})
        skips = [int(c.split(' skip=')[1].split()[0]) // 16 for c in tablet.commands() if c.startswith('dd if=')]
        self.assertEqual(skips, [0, 1, 1, 2, 2, 3, 4, 5])
        self.assertEqual(self.output.getvalue().count('damaged reply'), 2)

    def test_a_pulled_cable_costs_the_piece_it_carried(self):
        tablet, session = self.attached()
        node = session.nodes['init_boot_a']
        tablet.cut_after = tablet.passed + int(PIECE * 1.34 * 2.5)
        plug = threading.Timer(1.5, tablet.plug)
        plug.start()
        self.addCleanup(plug.cancel)
        out = session.dir / 'copy'
        session.receive(node, 0, len(INIT_BOOT) // B, B, [out])
        self.assertEqual(out.read_bytes(), INIT_BOOT)
        skips = [int(c.split(' skip=')[1].split()[0]) // 16 for c in tablet.commands() if c.startswith('dd if=')]
        self.assertEqual(skips, [0, 1, 2, 2, 3, 4, 5])

    def test_a_write_is_not_repeated_after_the_cable_was_pulled(self):
        tablet, session = self.attached()
        source = session.dir / 'new.img'
        source.write_bytes(bytes(8 * B))
        session.upload('new.img', source, maint.common.sha(source))
        tablet.cut_after = tablet.passed + 1
        plug = threading.Timer(1, tablet.plug)
        plug.start()
        self.addCleanup(plug.cancel)
        with self.assertRaises(maint.LinkDrop):
            session.t('write', 'new.img', session.nodes['boot_a'], 0, B)
        self.assertEqual(session.t('file-sha', 'new.img'), {'sha256': maint.common.sha(source)})
        self.assertEqual(sum(' write new.img ' in c for c in tablet.commands()), 1)

    def test_a_host_that_stopped_in_an_upload_leaves_a_usable_server(self):
        tablet, session = self.attached()
        source = session.dir / 'boot.img'
        source.write_bytes(INIT_BOOT[:2 * PIECE])
        port, write = session.channel, transport.Serial.write

        def killed(self_, data, deadline):
            if len(data) > PIECE:
                write(self_, data[:PIECE // 2], deadline)
                raise KeyboardInterrupt
            write(self_, data, deadline)
        with mock.patch.object(transport.Serial, 'write', killed), self.assertRaises(KeyboardInterrupt):
            session.upload('boot.img', source, maint.common.sha(source))
        port.close()
        session.channel = None
        again = self.session()
        with mock.patch.object(transport.Serial, 'run', lambda self_, command, timeout=0, run=transport.Serial.run, **options:
                               run(self_, command, 15, **options)):
            again.upload('boot.img', source, maint.common.sha(source))
        self.assertEqual((tablet.root / 'run/pp/boot.img').read_bytes(), source.read_bytes())

    def test_a_reply_to_an_earlier_host_is_not_taken_for_this_ones(self):
        tablet, session = self.attached()
        first = transport.Serial(tablet.port)
        write = first.write

        def killed(data, deadline):
            write(data, deadline)
            if b'stale' in data:
                raise KeyboardInterrupt
        with mock.patch.object(first, 'write', killed), self.assertRaises(KeyboardInterrupt):
            first.run('sleep 1; echo stale', quiet=True)
        first.close()
        second = transport.Serial(tablet.port)
        self.addCleanup(second.close)
        self.assertEqual(second.run('echo fresh', quiet=True), 'fresh')

    def test_the_port_is_the_tablets_own(self):
        other = self.tablet(serial=OTHER)
        mine, session = self.attached()
        self.assertEqual(other.commands(), [])
        self.assertTrue(mine.commands())
        session.close_port()
        # the same serial number twice: nothing is opened
        self.tablets.append(types.SimpleNamespace(host=1, serial=SERIAL, port=other.port))
        with self.assertRaisesRegex(maint.Stop, 'Multiple serial devices; select one with --port'):
            session.shell('echo')
        self.assertEqual(other.commands(), [])
        # a port picked by hand that is another tablet's: refused before anything is sent to be written there
        with self.assertRaisesRegex(maint.Stop, f'tablet {SERIAL}'):
            maint.maint_attach(self.session(port=other.port))
        self.assertEqual(other.commands(), [':', 'cat /proc/cmdline'])

    def test_a_failed_command_says_why_and_a_silent_one_ends(self):
        tablet, session = self.attached()
        with self.assertRaisesRegex(maint.Stop, '^tablet: sdz1 is not a partition$'):
            session.t('zero', 'sdz1', 'boot_a', 0, 0)
        with self.assertRaises(maint.LinkDrop):
            session.shell('sleep 5', timeout=1)
        self.assertEqual(session.shell('echo after'), 'after\n')

    def test_an_environment_without_the_port_keeps_the_network_shell(self):
        session = self.session()
        session.save(maintenance={'channel': 'serial'})
        with mock.patch.object(session, 'wait_shell', side_effect=maint.Stop('network')), self.assertRaisesRegex(maint.Stop, 'network'):
            maint.maint_attach(session)
        self.assertFalse(session.over_serial())

    def test_a_rehearsal_opens_no_port_it_was_not_given(self):
        with mock.patch.dict(os.environ, PIANO_TEST_NO_REAL_DEVICE='1'):
            session = self.session()
            self.assertFalse(session.port_attached())
            session.save(maintenance={'channel': 'serial'})
            with mock.patch.object(transport, 'Serial', side_effect=AssertionError('a real port')), \
                    self.assertRaisesRegex(maint.Stop, 'a rehearsal opens no serial port'):
                session.shell('echo')
        self.ports.assert_not_called()


if __name__ == '__main__':
    unittest.main()
