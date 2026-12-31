#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_transport.py (adapted; ../NOTICE-full-serial-1227.md).
"""Exercise real host framing against a PTY and a command-recording executable."""
import base64
import contextlib
import io
import json
import os
from pathlib import Path
import plistlib
import pty
import select
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
import unittest.mock

INSTALLER = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(INSTALLER))
import transport
from transport import Fastboot, Serial


def usb_device(serial, *ports, children=(), kind='IOUSBHostDevice'):
    entry = {'IOObjectClass': kind, 'IOObjectInheritance': ['IOUSBDevice', 'IOUSBHostDevice'],
             'IORegistryEntryChildren': list(children)}
    if kind != 'IOUSBHostDevice':
        entry['IOObjectInheritance'].append(kind)
    if serial is not None:
        entry['USB Serial Number'] = serial
    for port in ports:
        client = {'IOObjectInheritance': ['IOSerialBSDClient'], 'IOCalloutDevice': port}
        driver = {'IOObjectInheritance': ['AppleUSBACMData'], 'IORegistryEntryChildren': [client]}
        entry['IORegistryEntryChildren'].append(
            {'IOObjectInheritance': ['IOUSBHostInterface'], 'IORegistryEntryChildren': [driver]})
    return entry


class TransportTest(unittest.TestCase):
    # Small pieces: a pseudo-terminal passes a kilobyte at a time, and the framing is the same at any size.
    @unittest.mock.patch.object(transport, 'CHUNK', 16 * 4096)
    def test_serial_roundtrip_and_exit_status(self):
        master, slave = pty.openpty()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / 'input.bin'
            # Two and a half pieces: incompressible bytes, then a padded image's zeros and text.
            source.write_bytes(os.urandom(transport.CHUNK) + bytes(transport.CHUNK) + bytes(range(256)) * (transport.CHUNK // 512))
            upload = root / 'upload.bin'
            output = root / 'output.bin'
            # The actual target server is POSIX shell; run it through bash so the
            # host checks framing, terminal echo and exit propagation unchanged.
            command = ['bash', str(INSTALLER / 'server')]
            process = subprocess.Popen(command,
                                       stdin=master, stdout=master, stderr=master,
                                       start_new_session=True)
            try:
                log = io.StringIO()
                with contextlib.redirect_stdout(log):
                    serial = Serial(os.ttyname(slave))
                    self.assertEqual(serial.run("printf 'first\\nsecond\\n'"), 'first\nsecond')
                    self.assertEqual(serial.run("printf 'log \\356 byte'"), 'log \ufffd byte')
                    before = serial.sequence
                    serial.upload(source, str(upload))
                    # One command clears the target, then one per piece; the line is framed again right after.
                    self.assertEqual(serial.sequence - before, 1 + 3)
                    self.assertEqual(upload.read_bytes(), source.read_bytes())
                    self.assertEqual(serial.run('echo after'), 'after')
                    before = serial.sequence
                    serial.download(str(upload), output)
                    # One command for the size, then one per piece.
                    self.assertEqual(serial.sequence - before, 1 + 3)
                    self.assertEqual(source.read_bytes(), output.read_bytes())
                    # The line loses a newline of the first piece, which base64 does not need, a character of the second
                    # and half of the third: the last two are asked for again.
                    damage = {1: lambda t: t.replace('\n', '', 1), 2: lambda t: t[:40] + t[41:],
                              3: lambda t: t[:40] + 'AT\r' + t[40:], 5: lambda t: t[:len(t) // 2]}
                    skips = []

                    def lossy(command, run=serial.run, **options):
                        reply = run(command, **options)
                        if not command.startswith('dd '):
                            return reply
                        skips.append(int(command.partition(' skip=')[2].split()[0]))
                        return damage.get(len(skips), lambda t: t)(reply)
                    with unittest.mock.patch.object(serial, 'run', lossy):
                        serial.download(str(upload), root / 'again.bin')
                        self.assertEqual(source.read_bytes(), (root / 'again.bin').read_bytes())
                        self.assertEqual(skips, [0, 16, 16, 16, 32, 32])
                        damage.update(dict.fromkeys(range(7, 99), lambda t: t[:-9]))
                        with self.assertRaisesRegex(RuntimeError, f'Download of .* at byte 0 failed {transport.TRIES} times'):
                            serial.download(str(upload), root / 'broken.bin')
                    with self.assertRaises(RuntimeError):
                        serial.run('exit 7')
                    with self.assertRaisesRegex(RuntimeError, 'missing'):
                        serial.download(str(root / 'missing'), root / 'missing.out')
                    serial.close()
                # The log names the transfer once and then reports progress only.
                uploads = [line for line in log.getvalue().splitlines() if line.startswith('SERIAL upload')]
                self.assertEqual(uploads[0], f'SERIAL upload {source} -> {upload} ({source.stat().st_size} bytes)')
                self.assertEqual([line.split()[2] for line in uploads[1:]], ['40%', '80%', '100%'])
            finally:
                process.terminate()
                process.wait(timeout=5)
                os.close(master)
                os.close(slave)

    def test_installer_port_is_chosen_by_tablet_serial(self):
        # The trial boot's macOS debug gadget adds ACM ports with its own serial number next to the installer's.
        ports = {'/dev/ttyACM0': 'ERHAIDBG', '/dev/ttyACM1': 'ERHAIDBG', '/dev/ttyACM2': '28330443'}
        with unittest.mock.patch.object(transport.glob, 'glob', lambda p: sorted(ports) if 'ttyACM' in p else []), \
                unittest.mock.patch.object(transport, 'UDEV', Path('/nonexistent/udev')), \
                unittest.mock.patch.object(transport, 'usb_serial', lambda tty: ports['/dev/' + tty]):
            self.assertEqual(transport.installer_ports('28330443'), ['/dev/ttyACM2'])
            self.assertEqual(transport.installer_ports(None), sorted(ports))

    def test_installer_port_waits_for_udev(self):
        # 12-10: a freshly booted RAM installer's node was opened before udev had given it the plugdev group (EACCES).
        # With udevd running, a node counts once its /dev/serial/by-id link exists, which udev makes after the rules.
        links = {'/dev/serial/by-id/usb-Linux_USB_gadget_Erhai_RAM_installer_28330443-if00': '/dev/ttyACM2'}
        found = {'/dev/ttyACM*': ['/dev/ttyACM2'], '/dev/serial/by-id/*': []}
        with tempfile.TemporaryDirectory() as tmp, \
                unittest.mock.patch.object(transport, 'UDEV', Path(tmp)), \
                unittest.mock.patch.object(transport.glob, 'glob', lambda p: found.get(p, [])), \
                unittest.mock.patch.object(transport.os.path, 'realpath', lambda p: links.get(p, p)), \
                unittest.mock.patch.object(transport, 'usb_serial', lambda tty: '28330443'):
            self.assertEqual(transport.installer_ports('28330443'), [])
            found['/dev/serial/by-id/*'] = sorted(links)
            self.assertEqual(transport.installer_ports('28330443'), ['/dev/ttyACM2'])

    def test_macos_installer_port_is_chosen_by_usb_device_serial(self):
        ram = '/dev/cu.usbmodemdecafbad1'
        other = '/dev/cu.usbmodemdecafbad11'
        serialless = '/dev/cu.usbmodemfeedface1'
        debug = [f'/dev/cu.usbmodemERHAIDBG{i}' for i in (1, 3, 5)]
        ports = [*debug, ram, other, serialless]
        registry = plistlib.dumps([
            usb_device('ERHAIDBG', *debug),
            # A downstream device must override the upstream hub's serial, even when it has none.
            usb_device('feedface', children=(
                usb_device('decafbad', ram, kind='FixtureUSBHostDevice'),
                usb_device(None, serialless, kind='FixtureUSBHostDevice'),
            )),
            usb_device('decafbad1', other),
        ])
        with unittest.mock.patch.object(transport.glob, 'glob', lambda p: ports if 'usbmodem' in p else []), \
                unittest.mock.patch.object(transport.subprocess, 'check_output', return_value=registry) as ioreg:
            self.assertEqual(transport.installer_ports(None), ports)
            ioreg.assert_not_called()
            self.assertEqual(transport.installer_ports('decafbad'), [ram])
            self.assertEqual(transport.installer_ports('decafbad1'), [other])
            self.assertEqual(transport.installer_ports('feedface'), [])
            self.assertEqual(transport.installer_ports('missing'), [])
            ioreg.reset_mock()
            self.assertEqual(transport.installer_ports(), ports)
            ioreg.assert_not_called()

    @unittest.mock.patch.object(transport, 'IOREG_PAUSE', 0)
    def test_macos_registry_errors_explain_the_port_override(self):
        with unittest.mock.patch.object(transport.glob, 'glob',
                                        lambda p: ['/dev/cu.usbmodemother1'] if 'usbmodem' in p else []), \
                unittest.mock.patch.object(transport.subprocess, 'check_output') as ioreg:
            ioreg.return_value = b''
            self.assertEqual(transport.installer_ports('fixture'), [])
            for data in (b'not a plist', b'<?xml version="1.0"?><plist><array>', plistlib.dumps({})):
                with self.subTest(data=data):
                    ioreg.return_value = data
                    with self.assertRaisesRegex(RuntimeError, r'ioreg: invalid plist.*--port'):
                        transport.installer_ports('fixture')
            for error, detail in ((subprocess.CalledProcessError(1, 'ioreg', output=b'', stderr=b'access denied'),
                                   'access denied'), (OSError('launch failed'), 'launch failed')):
                with self.subTest(error=error):
                    ioreg.side_effect = error
                    with self.assertRaisesRegex(RuntimeError, f'ioreg: {detail}.*--port'):
                        transport.installer_ports('fixture')

    @unittest.mock.patch.object(transport, 'IOREG_PAUSE', 0)
    def test_a_failing_ioreg_is_asked_again_and_then_the_port_names_decide(self):
        # 12-31: "can't obtain child", while a camera on the same computer came and went.
        ram = '/dev/cu.usbmodemdecafbad1'
        ports = ['/dev/cu.usbmodemPIANODECAFBAD1', ram, '/dev/cu.usbmodemdecafbad11', '/dev/cu.usbmodem14201']
        broken = subprocess.CalledProcessError(1, 'ioreg', output=b'<plist>', stderr=b"ioreg: error: can't obtain child")
        registry = plistlib.dumps([usb_device('decafbad', ram)])
        with unittest.mock.patch.object(transport.glob, 'glob', lambda p: ports if 'usbmodem' in p else []), \
                unittest.mock.patch.object(transport.subprocess, 'check_output', side_effect=[broken, broken, registry]) as ioreg:
            self.assertEqual(transport.installer_ports('decafbad'), [ram])
            self.assertEqual(ioreg.call_count, 3)
            ioreg.side_effect = broken
            self.assertEqual(transport.installer_ports('decafbad'), [ram])
            with self.assertRaisesRegex(RuntimeError, "can't obtain child"):
                transport.installer_ports('missing')

    @unittest.mock.patch.object(transport, 'IOREG_PAUSE', 0)
    def test_waiting_for_the_port_outlives_a_failing_ioreg(self):
        broken = subprocess.CalledProcessError(1, 'ioreg', output=b'', stderr=b"can't obtain child")
        with unittest.mock.patch.object(transport.glob, 'glob', lambda p: ['/dev/cu.usbmodem14201'] if 'usbmodem' in p else []), \
                unittest.mock.patch.object(transport.subprocess, 'check_output', side_effect=broken) as ioreg, \
                unittest.mock.patch.object(transport.time, 'monotonic', side_effect=[0, 1, 2, 3]), \
                unittest.mock.patch.object(transport.time, 'sleep'):
            with self.assertRaisesRegex(RuntimeError, "can't obtain child"):
                Serial(serial='decafbad', timeout=2.5)
            self.assertEqual(ioreg.call_count, 9)

    def test_macos_installers_are_known_by_their_product(self):
        pad, debug, camera = usb_device('decafbad', '/dev/cu.usbmodemdecafbad1'), usb_device('PIANODECAFBAD', '/dev/cu.usbmodemX1'), usb_device(None)
        pad['USB Product Name'], debug['USB Product Name'] = 'Piano RAM installer', 'piano macOS debug'
        with unittest.mock.patch.object(transport.sys, 'platform', 'darwin'), \
                unittest.mock.patch.object(transport.glob, 'glob', lambda p: ['/dev/cu.usbmodemdecafbad1']), \
                unittest.mock.patch.object(transport.subprocess, 'check_output', return_value=plistlib.dumps([camera, debug, pad])):
            self.assertEqual(transport.installers(), {'decafbad': '/dev/cu.usbmodemdecafbad1'})

    def test_macos_serial_waits_past_debug_ports_for_the_ram_installer(self):
        ram = '/dev/cu.usbmodemdecafbad1'
        debug = [f'/dev/cu.usbmodemERHAIDBG{i}' for i in (1, 3, 5)]
        ports = iter([debug, [*debug, ram]])
        debug_device = usb_device('ERHAIDBG', *debug)
        registries = [plistlib.dumps([debug_device]), plistlib.dumps([debug_device, usb_device('decafbad', ram)])]
        with unittest.mock.patch.object(transport.glob, 'glob', lambda p: next(ports) if 'usbmodem' in p else []), \
                unittest.mock.patch.object(transport.subprocess, 'check_output', side_effect=registries), \
                unittest.mock.patch.object(transport.Path, 'exists', return_value=True), \
                unittest.mock.patch.object(transport.time, 'sleep') as sleep, \
                unittest.mock.patch.object(transport.os, 'open', return_value=42) as open_port, \
                unittest.mock.patch.object(transport.tty, 'setraw'), \
                unittest.mock.patch.object(transport.termios, 'tcgetattr', return_value=[0] * 7), \
                unittest.mock.patch.object(transport.termios, 'tcsetattr'):
            Serial(serial='decafbad')
            sleep.assert_called_once_with(1)
            open_port.assert_called_once_with(ram, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)

    def test_fastboot_executable_records_exact_argv(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            fake = root / 'fake-fastboot'
            log = root / 'commands.jsonl'
            fake.write_text('#!' + sys.executable + '\nimport sys,json\n'
                            'with open(' + repr(str(log)) + ', "a") as out: out.write(json.dumps(sys.argv[1:])+"\\n")\n'
                            'print("(bootloader) current-slot: a\\nOKAY")\n')
            fake.chmod(0o755)
            fb = Fastboot('FIXTURE', str(fake))
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(fb.variable('current-slot'), 'a')
                fb.flash('macos', root / 'disk image.sparse')
            commands = [json.loads(line) for line in log.read_text().splitlines()]
            self.assertEqual(commands, [['-s', 'FIXTURE', 'getvar', 'current-slot'],
                              ['-s', 'FIXTURE', '-S', '256M', 'flash', 'macos', str(root / 'disk image.sparse')]])

    def test_channel_waits_for_every_partition_whatever_disk_answers_first(self):
        channel = (INSTALLER / 'maintenance/installer-channel').read_text()
        wait = channel[channel.index('has_partitions() {'):channel.index('# A host that reconnects')]
        with tempfile.TemporaryDirectory(prefix='with spaces ') as directory:
            root = Path(directory)
            block, late = root / 'block', root / 'late'
            late.mkdir()

            def disk(where, name, *partitions):
                (where / name).mkdir(parents=True)
                (where / name / 'uevent').write_text(f'DEVNAME={name}\nDEVTYPE=disk\n')
                for number, label in partitions:
                    (where / f'{name}{number}').mkdir()
                    (where / f'{name}{number}/uevent').write_text(f'DEVNAME={name}{number}\nPARTN={number}\nPARTNAME={label}\n')
            # A small unit of the UFS and a USB disk answered first; the boot partitions' unit is still being probed, and
            # names like theirs do not count.
            disk(block, 'sda', (1, 'xbl_a'))
            disk(block, 'sdb', (1, 'my_super'), (2, 'boot_ab'))
            disk(block, 'sdc', (33, 'super'), (34, 'userdata'))
            disk(late, 'sde', (12, 'boot_a'), (13, 'boot_b'), (20, 'init_boot_a'), (30, 'vendor_boot_a'))
            script = (f'sleep() {{ echo wait; mv {shlex.quote(str(late))}/* {shlex.quote(str(block))}/; }}\n' +
                      wait.replace('/sys/class/block/', f'{shlex.quote(str(block))}/') + 'echo "$i"\n')
            got = subprocess.run(['sh', '-c', script], check=True, capture_output=True, text=True)
            self.assertEqual((got.stdout, got.stderr), ('wait\n1\n', ''))

    def test_gadget_is_bound_once_with_both_functions_after_the_type_c_host(self):
        text = (INSTALLER / 'maintenance/usb-diag').read_text()
        for ucsi, mode in ((True, 'ncm'), (False, 'ncm'), (False, 'acm')):
            with self.subTest(ucsi=ucsi, mode=mode), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                g = root / 'gadget/piano-diag'
                for name in ('gadget', 'udc/a600000.usb', 'typec', 'module', 'bin', 'run'):
                    (root / name).mkdir(parents=True)
                if ucsi:
                    (root / 'module/ucsi_glink').mkdir()
                (root / 'cmdline').write_text('piano.diag=maintenance androidboot.serialno=0a0b00c3\n')
                (root / 'network').write_text('PIANO_DEVICE_IP=192.0.2.2\nPIANO_HOST_IP=192.0.2.1\n'
                                              'PIANO_DEVICE_MAC=02:00:5e:00:53:20\nPIANO_HOST_MAC=02:00:5e:00:53:21\n')  # privacy-scan: ok (documentation addresses)
                for tool in ('ip', 'udhcpd'):
                    (root / 'bin' / tool).write_text('#!/bin/sh\n')
                    (root / 'bin' / tool).chmod(0o755)
                # The partner comes at the third look. What the gadget has when it is bound, and how often, goes to a log.
                script = (f'n=0; sleep() {{ n=$((n + 1)); echo wait; [ "$n" -lt 3 ] || mkdir -p {root}/typec/port0-partner; '
                          f'[ ! -e {g}/UDC ] || echo bound-early; }}\nset -- {mode}\n' +
                          text.replace('/sys/kernel/config/usb_gadget', f'{root}/gadget').replace('/sys/module', f'{root}/module')
                          .replace('/sys/class/typec', f'{root}/typec').replace('/sys/class/udc', f'{root}/udc')
                          .replace('/proc/cmdline', f'{root}/cmdline').replace('/etc/piano-network', f'{root}/network')
                          .replace('/dev/kmsg', f'{root}/kmsg').replace('/run/udhcpd', f'{root}/run/udhcpd')
                          .replace('echo "$udc" >"$g/UDC"', 'ls "$g/configs/c.1" | grep [.]; echo "$udc" >>"$g/UDC"'))
                got = subprocess.run(['sh', '-c', script], capture_output=True, text=True,
                                     env={'PATH': f'{root}/bin:/usr/bin:/bin'})
                self.assertEqual((got.returncode, got.stderr), (0, ''))
                functions = ['acm.GS0'] + (['ncm.usb0'] if mode == 'ncm' else [])
                # Without a driver that switches the port nothing is waited for.
                self.assertEqual(got.stdout.split(), ['wait'] * (3 if ucsi else 0) + functions)
                self.assertEqual((g / 'UDC').read_text(), 'a600000.usb\n')
                self.assertEqual((g / 'strings/0x409/serialnumber').read_text(), 'piano-0a0b00c3\n')
                self.assertEqual([(g / n).read_text() for n in ('bDeviceClass', 'bDeviceSubClass', 'bDeviceProtocol')],
                                 ['0xef\n', '0x02\n', '0x01\n'])
                # The product string is the one the udev rules look for.
                rules = (INSTALLER / transport.RULE).read_text()
                self.assertEqual(rules.count((g / 'strings/0x409/product').read_text().strip()), 3)

    def test_channel_stays_across_tty_hangup(self):
        channel = (INSTALLER / 'maintenance/installer-channel').read_text()
        loop = channel[channel.index('# A host that reconnects'):]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            fake_bin = root / 'bin'
            fake_bin.mkdir()
            stty_log = root / 'stty.log'
            real_stty = shutil.which('stty')
            self.assertIsNotNone(real_stty)
            (fake_bin / 'stty').write_text(
                f'#!/bin/sh\nprintf "%s %s\\n" "$PPID" "$*" >>{shlex.quote(str(stty_log))}\n'
                f'exec {shlex.quote(real_stty)} "$@"\n'
            )
            (fake_bin / 'stty').chmod(0o755)
            fake_server = fake_bin / 'installer-server'
            fake_server.write_text((INSTALLER / 'server').read_text())
            fake_server.chmod(0o755)

            m1, s1 = pty.openpty()
            m2, s2 = pty.openpty()
            tty_node = root / 'ttyGS0'
            os.symlink(os.ttyname(s1), tty_node)
            script = root / 'run-channel.sh'
            script.write_text(f'export PATH={shlex.quote(str(fake_bin))}:/usr/bin:/bin\n' +
                              loop.replace('/dev/ttyGS0', str(tty_node)))

            def read_until(fd, needle, timeout=5.0):
                buf = b''
                deadline = time.monotonic() + timeout
                while needle not in buf:
                    rem = deadline - time.monotonic()
                    if rem <= 0:
                        self.fail(f'timed out waiting for {needle!r}; got {buf!r}')
                    if not select.select([fd], [], [], rem)[0]:
                        self.fail(f'timed out waiting for {needle!r}; got {buf!r}')
                    chunk = os.read(fd, 4096)
                    if not chunk:
                        self.fail(f'unexpected EOF waiting for {needle!r}; got {buf!r}')
                    buf += chunk
                return buf

            proc = subprocess.Popen(['sh', str(script)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                os.write(m1, b'I1 echo first\n')
                first = read_until(m1, b'END I1 0')
                self.assertIn(b'BEGIN I1\nfirst\n', first)

                # Swap ttyGS0 to the second PTY, then hang up the first PTY (real EOF).
                tmp_link = root / 'ttyGS0.next'
                os.symlink(os.ttyname(s2), tmp_link)
                os.replace(tmp_link, tty_node)
                os.close(m1)
                m1 = None
                os.close(s1)
                s1 = None

                os.write(m2, b'I2 echo second\n')
                second = read_until(m2, b'END I2 0')
                self.assertIn(b'BEGIN I2\nsecond\n', second)
                self.assertIsNone(proc.poll(), 'the channel ended with its first host')
            finally:
                proc.terminate()
                try:
                    _, stderr = proc.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    _, stderr = proc.communicate()
                for fd in (m1, s1, m2, s2):
                    if fd is not None:
                        os.close(fd)

            self.assertEqual(proc.returncode, -signal.SIGTERM)
            self.assertEqual(stderr, '')
            stty_entries = stty_log.read_text().splitlines()
            self.assertEqual(stty_entries, [f'{proc.pid} raw -echo', f'{proc.pid} raw -echo'])


if __name__ == '__main__':
    unittest.main()
