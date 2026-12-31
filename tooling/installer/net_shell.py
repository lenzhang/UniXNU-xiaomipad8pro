#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The installer environment's USB network and the shell on it. Off until the computer asks for it over the serial port:

    python3 /opt/piano/src/tooling/installer/net_shell.py on

prints one JSON line ({"device": ADDRESS, "host": ADDRESS, "port": N, "already": BOOL}), and a second later rebinds the USB gadget
once, with a network function (NCM) behind the serial one. The serial port goes away for that moment and comes back as it was: the
USB identity and its place in the gadget do not change. Every start of the environment is serial alone again.

The shell has no login, as the serial port has none, so it is reachable from the cable only: the socket is bound to the USB
interface itself (SO_BINDTODEVICE). An address alone would not do, as Linux takes packets for any of its addresses on every
interface, Wi-Fi's too. It answers one peer, the computer's end of the link.

A client (tooling/persist/maint-shell.py) sends one line, HELLO and a JSON object {"run": COMMAND, "timeout": SECONDS}, then the
command's standard input until it shuts its side down. The answer is frames of a kind (1 byte), a length (4, big-endian) and data:
'1' standard output, '2' standard error, 'x' the exit status, the last. The line keeps a web page in the computer's browser out:
an HTTP request does not start with it. The command ends when its output does, so one left in the background needs its own."""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import secrets
import signal
import socket
import socketserver
import struct
import subprocess
import sys
import threading
import time

HELLO = b'PIANO-SHELL 1 '
FRAME = struct.Struct('>cI')
PORT = 2323
# The links' own /16: 10.80 is the USB debug link's and the older maintenance image's (docs/persistent-boot.md).
NETWORK = '10.81'
GADGET = Path('/sys/kernel/config/usb_gadget/piano-installer')
STATE = Path('/run/piano/net-shell.json')
LOG = '/run/piano/net-shell.log'
ENVIRONMENT = {'PATH': '/usr/sbin:/usr/bin:/bin', 'LC_ALL': 'C', 'HOME': '/run'}   # as installer-server's


def link(serial):
    """The /30 and the MACs of a tablet's link, from a digest of its USB serial number: two tablets on one computer differ, and
    neither an address nor a MAC tells the number. A tablet without one gets a link of this start's own."""
    digest = hashlib.sha256(b'piano installer link\0' + (serial.strip().lower() or secrets.token_hex(16)).encode()).digest()
    net = f'{NETWORK}.{digest[0]}.'
    base = digest[1] & 0xfc
    mac = '06:' + digest[2:6].hex(':') + ':'   # 06: locally administered, unicast
    return dict(host=f'{net}{base + 1}', device=f'{net}{base + 2}', port=PORT,
                host_mac=f'{mac}{digest[6] | 1:02x}', device_mac=f'{mac}{digest[6] & 0xfe:02x}')


def rebind(ends, gadget=GADGET):
    """Put the network function behind the serial one. Whatever fails, the serial port is bound again."""
    udc = (gadget / 'UDC').read_text().strip()
    (gadget / 'UDC').write_text('\n')
    joined = gadget / 'configs/c.1/ncm.usb0'
    # Two functions, each a pair of interfaces that its association descriptor groups (as maintenance/usb-diag).
    device_class = dict(bDeviceClass='0xef', bDeviceSubClass='0x02', bDeviceProtocol='0x01')
    try:
        function = gadget / 'functions/ncm.usb0'
        function.mkdir(exist_ok=True)
        (function / 'dev_addr').write_text(ends['device_mac'] + '\n')
        (function / 'host_addr').write_text(ends['host_mac'] + '\n')
        joined.symlink_to(function)
        for name, value in device_class.items():
            (gadget / name).write_text(value + '\n')
        (gadget / 'UDC').write_text(udc + '\n')
    except OSError:
        joined.unlink(missing_ok=True)
        for name in device_class:
            (gadget / name).write_text('0x00\n')
        (gadget / 'UDC').write_text(udc + '\n')
        raise
    return (function / 'ifname').read_text().strip()


def address(interface, ends):
    """This end's address, and a DHCP server with the one lease for the other. It names no router and no DNS server, so the
    computer's own connection stays its default."""
    subprocess.run(['ip', 'address', 'add', ends['device'] + '/30', 'dev', interface], check=True)
    subprocess.run(['ip', 'link', 'set', interface, 'up'], check=True)
    leases = Path('/run/piano/udhcpd.leases')
    leases.touch()
    conf = Path('/run/piano/udhcpd.conf')
    conf.write_text(f'start {ends["host"]}\nend {ends["host"]}\ninterface {interface}\nlease_file {leases}\n'
                    'pidfile /run/piano/udhcpd.pid\nmax_leases 1\noption subnet 255.255.255.252\n')
    subprocess.run(['busybox', 'udhcpd', str(conf)], check=True)


def mark():
    """Session activity, as installer-server marks it: init's deadline counts from here."""
    if Path('/etc/installer-board').exists():
        subprocess.run(['installer-mark'], env=ENVIRONMENT)
        Path('/run/installer-host').touch()


class Command(socketserver.StreamRequestHandler):
    def handle(self):
        if self.client_address[0] != self.server.peer:
            return
        self.request.settimeout(10)
        try:
            line = self.rfile.readline(1 << 20)
            if not line.startswith(HELLO):
                return
            request = json.loads(line[len(HELLO):])
            command, timeout = request['run'], float(request['timeout'])
        except (OSError, ValueError, KeyError, TypeError):
            return
        self.request.settimeout(None)
        mark()
        self.lock = threading.Lock()
        self.process = subprocess.Popen(['/bin/sh', '-c', command], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, env=ENVIRONMENT, cwd='/', start_new_session=True)
        deadline = time.monotonic() + timeout
        threading.Thread(target=self.feed, daemon=True).start()
        pumps = [threading.Thread(target=self.pump, args=pair, daemon=True)
                 for pair in ((b'1', self.process.stdout), (b'2', self.process.stderr))]
        for pump in pumps:
            pump.start()
        try:
            for pump in pumps:
                pump.join(max(0, deadline - time.monotonic()))
                if pump.is_alive():
                    raise subprocess.TimeoutExpired(command, timeout)
            status = self.process.wait(max(0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            self.kill()
            self.process.wait()
            status = 124
        mark()
        self.send(b'x', struct.pack('>I', status if status >= 0 else 128 - status))
        try:
            self.request.shutdown(socket.SHUT_RD)   # ends feed(), which else holds the stream that is closed next
        except OSError:
            pass

    def kill(self):
        try:
            os.killpg(self.process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass

    def send(self, kind, data):
        try:
            with self.lock:
                self.request.sendall(FRAME.pack(kind, len(data)) + data)
            return True
        except OSError:
            return False

    def feed(self):
        try:
            with self.process.stdin as stdin:
                while data := self.rfile.read1(1 << 16):
                    stdin.write(data)
                    stdin.flush()
        except (OSError, ValueError):
            pass   # the command does not read all of it, or the client is gone

    def pump(self, kind, stream):
        with stream:
            while data := stream.read1(1 << 16):
                if not self.send(kind, data):
                    self.kill()   # nobody listens any more
                    return


class Shell(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, where, peer, interface=None):
        self.peer, self.interface = peer, interface
        super().__init__(where, Command)

    def server_bind(self):
        if self.interface:
            self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, self.interface.encode() + b'\0')
        super().server_bind()


def on():
    STATE.parent.mkdir(parents=True, exist_ok=True)
    # The server holds this lock as long as it lives, from before the answer is printed.
    lock = os.open(str(STATE) + '.lock', os.O_RDWR | os.O_CREAT, 0o600)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print(json.dumps(dict(json.loads(STATE.read_text()), already=True)))
        return
    ends = link((GADGET / 'strings/0x409/serialnumber').read_text())
    answer = {name: ends[name] for name in ('device', 'host', 'port')}
    STATE.write_text(json.dumps(answer))
    print(json.dumps(dict(answer, already=False)), flush=True)
    if os.fork():
        return
    # Away from the serial port, which the rebind hangs up, and after its server has sent the answer and the end of this command.
    os.setsid()
    null, log = os.open(os.devnull, os.O_RDONLY), os.open(LOG, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
    for source, target in ((null, 0), (log, 1), (log, 2)):
        os.dup2(source, target)
    time.sleep(1)
    interface = rebind(ends)
    address(interface, ends)
    print(f'net-shell: on {interface}', flush=True)
    Shell((ends['device'], PORT), ends['host'], interface).serve_forever()


if __name__ == '__main__':
    if sys.argv[1:] != ['on']:
        sys.exit(__doc__)
    on()
