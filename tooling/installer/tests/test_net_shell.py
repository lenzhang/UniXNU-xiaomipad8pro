#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The USB network's shell and its client: the real server on this computer's loopback, and installer-server on a pseudo-terminal."""
import contextlib
import importlib.util
import io
import ipaddress
import os
from pathlib import Path
import pty
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock
import zlib

INSTALLER = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(INSTALLER))
import net_shell
import transport

TOOL = INSTALLER.parent / 'persist/maint-shell.py'
spec = importlib.util.spec_from_file_location('maint_shell', TOOL)
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)
LOOP = '127.0.0.1'


class Link(unittest.TestCase):
    def test_the_ends_are_a_small_net_and_do_not_tell_the_serial_number(self):
        serials = [f'{n:08x}' for n in range(0x10203040, 0x10203040 + 64)]
        for serial in serials:
            ends = net_shell.link(serial)
            net = ipaddress.ip_network(ends['device'] + '/30', strict=False)
            self.assertEqual([str(host) for host in net.hosts()], [ends['host'], ends['device']])
            for mac in (ends['host_mac'], ends['device_mac']):
                self.assertRegex(mac, r'^06(:[0-9a-f]{2}){5}$')
            self.assertNotEqual(ends['host_mac'], ends['device_mac'])
            self.assertNotIn(serial[-4:], ends['host_mac'].replace(':', ''))
        self.assertGreater(len({net_shell.link(serial)['device'] for serial in serials}), 60)
        self.assertEqual(net_shell.link('0A0B00C3\n'), net_shell.link('0a0b00c3'))
        self.assertNotEqual(net_shell.link('')['host_mac'], net_shell.link('')['host_mac'])


class Gadget(unittest.TestCase):
    """A folder in place of configfs. The kernel's own answers (EBUSY, no endpoint) are write errors here."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.gadget = Path(folder.name) / 'piano-installer'
        for name in ('configs/c.1', 'functions/ncm.usb0', 'functions/acm.GS0'):
            (self.gadget / name).mkdir(parents=True)
        (self.gadget / 'configs/c.1/acm.GS0').symlink_to(self.gadget / 'functions/acm.GS0')
        (self.gadget / 'UDC').write_text('a600000.usb\n')
        (self.gadget / 'functions/ncm.usb0/ifname').write_text('usb0\n')
        self.log = []
        self.write = Path.write_text

    def rebind(self, refuse=lambda path, text: False):
        def write(path, text):
            self.log.append((path.name, text.strip()))
            if refuse(path, text):
                raise OSError(22, 'Invalid argument')
            return self.write(path, text)
        with mock.patch.object(Path, 'write_text', write):
            return net_shell.rebind(net_shell.link('0a0b00c3'), self.gadget)

    def test_one_rebind_adds_the_network_behind_the_serial_port(self):
        self.assertEqual(self.rebind(), 'usb0')
        self.assertEqual([text for name, text in self.log if name == 'UDC'], ['', 'a600000.usb'])
        self.assertEqual(self.log[0], ('UDC', ''))
        self.assertEqual(self.log[-1], ('UDC', 'a600000.usb'))
        self.assertTrue((self.gadget / 'configs/c.1/ncm.usb0').is_symlink())
        self.assertTrue((self.gadget / 'configs/c.1/acm.GS0').is_symlink())
        # What install.sh and install.cmd look for is not written again.
        self.assertFalse({'idVendor', 'idProduct', 'serialnumber', 'product'} & {name for name, _ in self.log})

    def test_a_refused_network_leaves_the_serial_port_bound(self):
        binds = []

        def refuse(path, text):
            if path.name == 'UDC' and text.strip():
                binds.append(text)
                return len(binds) == 1
        with self.assertRaises(OSError):
            self.rebind(refuse)
        self.assertEqual((self.gadget / 'UDC').read_text().strip(), 'a600000.usb')
        self.assertFalse((self.gadget / 'configs/c.1/ncm.usb0').is_symlink())
        self.assertEqual((self.gadget / 'bDeviceClass').read_text().strip(), '0x00')

    def test_the_start_is_serial_alone(self):
        init = (INSTALLER / 'init').read_text()
        self.assertNotIn('ncm', init)
        self.assertNotIn('net_shell', init)
        self.assertIn(f"echo '{transport.PRODUCT}'", init)
        self.assertIn(str(net_shell.GADGET), init)


class Server(unittest.TestCase):
    def setUp(self):
        self.server = net_shell.Shell((LOOP, 0), LOOP)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, kwargs=dict(poll_interval=0.05), daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)

    def execute(self, command, stdin=None, timeout=20):
        out, err = io.BytesIO(), io.BytesIO()
        status = tool.execute(LOOP, command, out, err, io.BufferedReader(io.BytesIO(stdin)) if stdin is not None else None, timeout, self.port)
        return status, out.getvalue(), err.getvalue()

    def test_status_and_both_outputs(self):
        self.assertEqual(self.execute("printf 'a\\r\\n\\377'; echo b >&2; exit 7"), (7, b'a\r\n\xff', b'b\n'))
        self.assertEqual(self.execute('kill -9 $$')[0], 137)
        self.assertEqual(self.execute('cat'), (0, b'', b''))

    def test_bytes_both_ways(self):
        data = os.urandom(6 << 20)
        self.assertEqual(self.execute('cat', data), (0, data, b''))
        self.assertEqual(self.execute('head -c 3', data), (0, data[:3], b''))

    def test_commands_side_by_side(self):
        started = time.monotonic()
        threads = [threading.Thread(target=self.execute, args=('sleep 1',)) for _ in range(5)]
        [t.start() for t in threads], [t.join() for t in threads]
        self.assertLess(time.monotonic() - started, 4)

    def test_a_command_past_its_time_ends_with_its_children(self):
        with tempfile.TemporaryDirectory() as folder:
            started = time.monotonic()
            self.assertEqual(self.execute(f'(sleep 3; : >{folder}/late) & echo on; wait', timeout=1)[:2], (124, b'on\n'))
            self.assertLess(time.monotonic() - started, 3)
            time.sleep(3)
            self.assertEqual(os.listdir(folder), [])

    def test_a_web_page_cannot_give_a_command(self):
        with tempfile.TemporaryDirectory() as folder:
            line = net_shell.HELLO + b'{"run": ": >' + folder.encode() + b'/in", "timeout": 5}\n'
            for first in (b'POST / HTTP/1.1\r\nHost: x\r\n\r\n', b'\n', net_shell.HELLO + b'nothing\n', net_shell.HELLO + b'[]\n'):
                with self.subTest(first=first), socket.create_connection((LOOP, self.port), timeout=5) as sock:
                    sock.sendall(first + line)
                    with contextlib.suppress(ConnectionResetError):
                        self.assertEqual(sock.recv(1), b'')
            self.assertEqual(os.listdir(folder), [])

    def test_only_the_other_end_of_the_cable_is_answered(self):
        self.server.peer = net_shell.NETWORK + '.0.1'
        with self.assertRaises(tool.Gone):
            self.execute('echo in')

    def test_the_socket_is_bound_to_the_interface_before_its_address(self):
        calls = []
        with mock.patch.object(net_shell.socket, 'SO_BINDTODEVICE', 25, create=True), \
                mock.patch.object(net_shell.socketserver.TCPServer, 'server_bind', lambda s: calls.append('bind')), \
                mock.patch.object(net_shell.socket, 'socket') as made:
            made.return_value.setsockopt.side_effect = lambda *a: calls.append(a)
            shell = net_shell.Shell.__new__(net_shell.Shell)
            shell.interface, shell.socket = 'usb0', made()
            shell.server_bind()
        self.assertEqual(calls, [(socket.SOL_SOCKET, 25, b'usb0\0'), 'bind'])

    @unittest.skipUnless(Path(tool.NC).exists() and sys.platform == 'darwin', "macOS's nc")
    def test_through_nc_where_macos_refuses_python(self):
        refused = OSError(tool.errno.EHOSTUNREACH, 'No route to host')
        with mock.patch.object(tool.socket, 'create_connection', side_effect=refused):
            data = os.urandom(1 << 20)
            self.assertEqual(self.execute('cat; exit 3', data), (3, data, b''))

    def test_files(self):
        with tempfile.TemporaryDirectory(prefix='with spaces ') as folder:
            here, there, back = (Path(folder) / name for name in ('here', "the 're", 'back'))
            here.write_bytes(os.urandom(300000))
            way = tool.Network(LOOP)
            with mock.patch.object(tool, 'execute', lambda *a, real=tool.execute: real(*a, self.port)):
                way.push(here, there, 20)
                self.assertEqual(there.read_bytes(), here.read_bytes())
                way.pull(there, back, 20)
                self.assertEqual(back.read_bytes(), here.read_bytes())
                with self.assertRaises(RuntimeError), contextlib.redirect_stderr(io.TextIOWrapper(io.BytesIO())):
                    way.pull(folder + '/missing', Path(folder) / 'none', 20)
                self.assertFalse((Path(folder) / 'none').exists())


class SerialLine(unittest.TestCase):
    """The way without a network: installer-server itself on a pseudo-terminal, its work folder outside /run."""

    def test_the_same_answers(self):
        master, slave = pty.openpty()
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        import tty
        tty.setraw(slave)
        server = subprocess.Popen(['sh', str(INSTALLER / 'server')], stdin=master, stdout=master, stderr=subprocess.DEVNULL)
        self.addCleanup(lambda: (server.kill(), server.wait(), os.close(master), os.close(slave)))
        line = tool.Line(os.ttyname(slave))
        run = line.serial.run
        # macOS has neither /run nor timeout.
        line.serial.run = lambda command, **k: run(re.sub(r'timeout -s KILL \d+ ', '', command.replace('/run/', folder.name + '/')), **k)
        out, err = io.BytesIO(), io.BytesIO()
        self.assertEqual(line.run("printf 'a\\r\\n\\377\\n\\n'\necho \"b\\\\\" >&2; exit 7", out, err, timeout=20), 7)
        self.assertEqual((out.getvalue(), err.getvalue()), (b'a\r\n\xff\n\n', b'b\\\n'))
        out, data = io.BytesIO(), os.urandom(3000)
        self.assertEqual(line.run('cat', out, err, io.BytesIO(data), 20), 0)
        self.assertEqual(out.getvalue(), data)
        self.assertEqual(os.listdir(folder.name), [])


class Choice(unittest.TestCase):
    """Which way maint-shell.py takes."""
    ONE, TWO = (net_shell.link(serial)['device'] for serial in ('0a0b00c3', '0c0d0093'))

    def choose(self, *options, links=(), ports=None, up=True, broken=False, on=None):
        self.opened = []
        now = [0.0]
        linked = iter([set(links)]) if on else None

        class FakeLine:
            def __init__(line, port):
                self.opened.append(port)
                line.port, line.serial = port, mock.Mock()
        ports = {'0a0b00c3': 'P1'} if ports is None else ports

        def sleep(seconds):
            now[0] += seconds
        args = ['maint-shell.py', *options, 'net']
        chosen = []
        with mock.patch.object(tool, 'linked', lambda: next(linked, {on}) if linked else set(links)), \
                mock.patch.object(tool, 'answers', lambda a: up), mock.patch.object(tool, 'Line', FakeLine), \
                mock.patch.object(tool.transport, 'installers', side_effect=RuntimeError('ioreg: x') if broken else None, return_value=ports), \
                mock.patch.object(tool.transport, 'installer_ports', lambda serial: ['NAMED']), \
                mock.patch.object(tool, 'switch_on', lambda line: (on or self.ONE, False)), \
                mock.patch.object(tool.time, 'monotonic', lambda: now[0]), mock.patch.object(tool.time, 'sleep', sleep), \
                mock.patch.object(sys, 'argv', args), contextlib.redirect_stderr(io.StringIO()) as said, contextlib.redirect_stdout(io.StringIO()):
            real = tool.tablet
            with mock.patch.object(tool, 'tablet', lambda a: chosen.append(real(a)) or chosen[0]):
                status = tool.main()
        self.said = said.getvalue()
        return status, chosen[0] if chosen else None

    def test_a_network_that_is_on_needs_no_serial_port(self):
        for broken in (False, True):
            status, way = self.choose(links=[self.ONE], broken=broken)
            self.assertEqual((status, way.address, self.opened), (0, self.ONE, []))

    def test_the_first_call_switches_it_on(self):
        status, way = self.choose(on=self.ONE)
        self.assertEqual((status, way.address, self.opened), (0, self.ONE, ['P1']))

    def test_without_a_network_the_serial_port_is_found_again(self):
        _, way = self.choose(up=False)
        self.assertEqual((way.port, self.opened), ('P1', ['P1', 'P1']))
        _, way = self.choose('--serial-only', links=[self.ONE])
        self.assertEqual(self.opened, ['P1'])

    def test_two_tablets_are_never_mixed_up(self):
        both = {'0a0b00c3': 'P1', '0c0d0093': 'P2'}
        for links in ([], [self.ONE], [self.ONE, self.TWO]):
            status, way = self.choose(links=links, ports=both)
            self.assertEqual((status, way, self.opened), (125, None, []))
            self.assertIn(self.ONE, self.said)
            self.assertIn(self.TWO, self.said)
            self.assertNotIn('0a0b00c3', self.said)
        _, way = self.choose('--tablet', self.TWO, links=[self.ONE], ports=both, on=self.TWO)
        self.assertEqual((way.address, self.opened), (self.TWO, ['P2']))
        _, way = self.choose('--serial', '0C0D0093', links=[self.ONE, self.TWO], ports=both)
        self.assertEqual((way.address, self.opened), (self.TWO, []))

    def test_no_tablet_and_no_registry(self):
        self.assertEqual(self.choose(ports={})[0], 125)
        self.assertEqual(self.choose(broken=True)[0], 125)
        self.assertIn('ioreg', self.said)
        self.choose('--serial', '0a0b00c3', broken=True, on=self.ONE)
        self.assertEqual(self.opened, ['NAMED'])

    def test_the_computers_addresses(self):
        net, other = net_shell.NETWORK, '10.' + '80'   # no whole address here: a release's files must not name one
        for text in (f'en9: flags\n\tinet {net}.7.41 netmask 0xfffffffc broadcast {net}.7.43\n\tinet {other}.7.41 netmask 0xfffffffc\n'
                     f'\tinet {net}.9.42 netmask 0xfffffffc\n\tinet {net}.8.1 netmask 0xffffff00\n',
                     f'7: enx0 inet {net}.7.41/30 brd {net}.7.43 scope global\n8: x inet {net}.8.1/24 scope global\n'):
            with mock.patch.object(tool.subprocess, 'run', return_value=mock.Mock(stdout=text)):
                self.assertEqual(tool.linked(), {net + '.7.42'})


class Screen(unittest.TestCase):
    def test_png(self):
        # 2 x 2 pixels, 4 bytes of padding a row: red, green / blue, white.
        pixels = bytes.fromhex('0000ff00 00ff0000 aaaaaaaa ff000000 ffffff00 aaaaaaaa')

        def run(command, out, err, stdin=None, timeout=0):
            out.write(b'2,2\n32\n12\n' if 'virtual_size' in command else pixels)
            return 0
        with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stdout(io.StringIO()):
            target = Path(folder) / 'screen.png'
            tool.screen(mock.Mock(run=run), target, 10)
            data = target.read_bytes()
        self.assertEqual(data[:8], b'\x89PNG\r\n\x1a\n')
        size, = struct.unpack('>I', data[33:37])
        self.assertEqual((struct.unpack('>IIBBBBB', data[16:29]), data[37:41]), ((2, 2, 8, 2, 0, 0, 0), b'IDAT'))
        self.assertEqual(zlib.decompress(data[41:41 + size]), bytes.fromhex('00 ff0000 00ff00 00 0000ff ffffff'))
        with self.assertRaises(RuntimeError):
            tool.png(2, 2, 12, pixels[:-1])


if __name__ == '__main__':
    unittest.main()
