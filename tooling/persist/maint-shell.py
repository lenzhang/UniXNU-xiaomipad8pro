#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Commands and files on a tablet in the installer environment (installer.img, "Piano RAM installer"), over USB.

    maint-shell.py run 'COMMAND'          its output, and its exit status; -i passes this program's standard input on
    maint-shell.py push LOCAL REMOTE
    maint-shell.py pull REMOTE LOCAL
    maint-shell.py screen OUT.png         what the tablet's screen shows
    maint-shell.py net                    only switch the network on, and print the tablet's address

The environment starts with a serial port alone. The first call asks it for the USB network (tooling/installer/net_shell.py), which
takes the serial port away for a moment: not while install.sh or install.cmd still copies files. Later calls use the network, several
at a time if need be. Without it (no DHCP on this computer, an older image without Python) everything goes over the serial port.
With two tablets, --tablet takes one's address; the addresses are listed, never the serial numbers.
Exit status 125: no tablet, or its connection broke; 124: the command ran out of --timeout."""
import argparse
import base64
import contextlib
import errno
import gzip
import hashlib
import io
import json
from pathlib import Path
import re
import secrets
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib

INSTALLER = Path(__file__).resolve().parents[1] / 'installer'
sys.path.insert(0, str(INSTALLER))
import net_shell  # noqa: E402
import transport  # noqa: E402
from transport import quote  # noqa: E402

LINK_WAIT = 30   # seconds for the gadget to come back and this computer to take its address
NC = '/usr/bin/nc'


class Gone(Exception):
    """No tablet, or no connection to it any more."""


def connect(address, port=net_shell.PORT):
    try:
        return socket.create_connection((address, port), timeout=3)
    except OSError as error:
        # macOS's Local Network privacy refuses Python under tmux or an agent's shell this way, and not Apple's own nc (localnet.py).
        if error.errno != errno.EHOSTUNREACH or not Path(NC).exists():
            raise
    ours, its = socket.socketpair()
    with its:
        subprocess.Popen([NC, '-G', '3', address, str(port)], stdin=its, stdout=its, stderr=subprocess.DEVNULL)
    return ours


def execute(address, command, out, err, stdin=None, timeout=180, port=net_shell.PORT):
    """Run COMMAND over the network, its output to the binary streams OUT and ERR; its exit status."""
    try:
        with connect(address, port) as sock, sock.makefile('rb') as answer:
            sock.settimeout(timeout + 15)
            sock.sendall(net_shell.HELLO + json.dumps(dict(run=command, timeout=timeout)).encode() + b'\n')

            def feed():
                try:
                    while stdin and (data := stdin.read1(1 << 16)):
                        sock.sendall(data)
                    sock.shutdown(socket.SHUT_WR)
                except (OSError, ValueError):
                    pass   # the command ended without reading all of it
            threading.Thread(target=feed, daemon=True).start()
            while True:
                head = answer.read(net_shell.FRAME.size)
                if len(head) < net_shell.FRAME.size:
                    raise Gone('the connection to the tablet ended')
                kind, size = net_shell.FRAME.unpack(head)
                data = answer.read(size)
                if len(data) < size:
                    raise Gone('the connection to the tablet ended')
                if kind == b'x':
                    return struct.unpack('>I', data)[0]
                stream = out if kind == b'1' else err
                stream.write(data)
                stream.flush()
    except OSError as error:
        raise Gone(f'the tablet does not answer ({error.strerror or error})') from None


def answers(address):
    try:
        return execute(address, ':', sys.stderr.buffer, sys.stderr.buffer, timeout=5) == 0
    except Gone:
        return False


def linked():
    """Addresses of the tablets whose network this computer has an address on."""
    command = ['/sbin/ifconfig'] if sys.platform == 'darwin' else ['ip', '-o', '-4', 'address']
    text = subprocess.run(command, capture_output=True, text=True).stdout
    ends = re.findall(r'inet (' + re.escape(net_shell.NETWORK) + r'\.\d+\.)(\d+)(?:/30| netmask 0xfffffffc)\b', text)
    return {f'{net}{int(end) + 1}' for net, end in ends if int(end) % 4 == 1}


class Network:
    def __init__(self, address):
        self.address = address

    def run(self, command, out, err, stdin=None, timeout=180):
        return execute(self.address, command, out, err, stdin, timeout)

    def push(self, local, remote, timeout):
        with open(local, 'rb') as source:
            status = self.run(f'cat >{quote(remote)}', sys.stderr.buffer, sys.stderr.buffer, source, timeout)
        if status:
            raise RuntimeError(f'the tablet did not take {remote}')

    def pull(self, remote, local, timeout):
        with open(local, 'xb') as target:
            status = self.run(f'cat {quote(remote)}', target, sys.stderr.buffer, timeout=timeout)
        if status:
            Path(local).unlink()
            raise RuntimeError(f'the tablet did not give {remote}')


class Line:
    """The same over the serial port: one command at a time, its output when it has ended."""

    def __init__(self, port):
        self.serial = transport.Serial(port, timeout=LINK_WAIT)

    def run(self, command, out, err, stdin=None, timeout=180):
        # The server reads a command as one line, and its answer is text.
        work = f'/run/maint-shell.{secrets.token_hex(4)}'
        text = base64.b64encode(command.encode()).decode()
        self.serial.run(f'mkdir {work} && echo {text} | base64 -d >{work}/c && : >{work}/0', quiet=True)
        try:
            if stdin:
                while data := stdin.read(transport.CHUNK):
                    self.serial.run(f"printf 'READY\\n'; head -n 1 | base64 -d >>{work}/0", data=base64.b64encode(data) + b'\n', quiet=True)
            status, *output = self.serial.run(
                f'timeout -s KILL {max(1, int(timeout))} sh {work}/c <{work}/0 >{work}/1 2>{work}/2; echo $?; '
                f"for n in 1 2; do gzip -c {work}/$n | base64 | tr -d '\\n'; echo; done", timeout=timeout + 60, quiet=True).split('\n')
        finally:
            self.serial.run(f'rm -r {work}', quiet=True)
        for stream, encoded in zip((out, err), output):
            stream.write(gzip.decompress(base64.b64decode(encoded)))
            stream.flush()
        # BusyBox's timeout ends with the signal's status, GNU's too for KILL.
        return 124 if int(status) == 137 else int(status)

    def push(self, local, remote, timeout):
        self.serial.upload(local, remote)

    def pull(self, remote, local, timeout):
        self.serial.download(remote, local)


def switch_on(line):
    """Ask the environment for the network, with this computer's copy of the program where the image has none; the tablet's address."""
    program = '/opt/piano/src/tooling/installer/net_shell.py'
    if line.serial.run(f'[ ! -f {program} ] || echo there', quiet=True) != 'there':
        program = '/run/net_shell.py'
        line.serial.upload(INSTALLER / 'net_shell.py', program)
    answer = json.loads(line.serial.run(f'python3 {program} on', quiet=True).splitlines()[-1])
    return answer['device'], answer['already']


def tablet(args):
    """The tablet's Network, or its Line."""
    wanted = args.tablet or (args.serial and net_shell.link(args.serial)['device'])
    addresses = set() if args.port or args.serial_only else linked()
    if wanted in addresses and answers(wanted):
        return Network(wanted)

    def ports():
        if args.port:
            return {None: args.port}
        found = {net_shell.link(serial)['device']: port for serial, port in transport.installers().items()}
        return {a: p for a, p in found.items() if wanted in (None, a)}
    try:
        lines, trouble = ports(), None
    except RuntimeError as error:
        # ioreg does not answer at all: with the serial number the port is still found by its name.
        lines, trouble = {}, error
        if args.serial:
            lines = {wanted: p for p in transport.installer_ports(args.serial)}
    if wanted is None and not args.port:
        both = sorted(addresses | set(lines))
        if len(both) > 1:
            raise Gone('more than one tablet: choose with --tablet ' + ' or '.join(both))
        if addresses and answers(both[0]):
            return Network(both[0])
    if not lines:
        raise Gone(str(trouble) if trouble else 'no tablet in the installer environment is connected')
    (address, port), = lines.items()
    line = Line(port)
    if args.serial_only:
        return line
    try:
        address, already = switch_on(line)
    except (RuntimeError, ValueError, IndexError) as error:
        print(f'maint-shell: no USB network in this environment ({str(error).strip()[-200:]}); over the serial port', file=sys.stderr)
        return line
    line.serial.close()
    deadline = time.monotonic() + (5 if already else LINK_WAIT)
    while time.monotonic() < deadline:
        time.sleep(1)
        if address in linked() and answers(address):
            return Network(address)
    print('maint-shell: the USB network did not come up on this computer; over the serial port', file=sys.stderr)
    deadline = time.monotonic() + LINK_WAIT
    while time.monotonic() < deadline:
        with contextlib.suppress(RuntimeError, OSError, ConnectionError):
            for port in ports().values():
                return Line(port)
        time.sleep(1)
    raise Gone('the serial port did not come back')


def png(width, height, stride, pixels):
    """The framebuffer's 32-bit XRGB (B, G, R, X in memory) as an 8-bit RGB PNG."""
    if len(pixels) < stride * height:
        raise RuntimeError(f'the framebuffer gave {len(pixels)} of {stride * height} bytes')
    rows = bytearray()
    for y in range(height):
        row = pixels[y * stride:y * stride + width * 4]
        line = bytearray(width * 3)
        line[0::3], line[1::3], line[2::3] = row[2::4], row[1::4], row[0::4]
        rows += b'\0' + line

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b''))


def screen(way, target, timeout):
    facts, pixels = io.BytesIO(), io.BytesIO()
    folder = '/sys/class/graphics/fb0'
    if way.run(f'cat {folder}/virtual_size {folder}/bits_per_pixel {folder}/stride', facts, sys.stderr.buffer, timeout=30):
        raise RuntimeError('the tablet has no framebuffer')
    width, height, bits, stride = map(int, facts.getvalue().replace(b',', b' ').split())
    if bits != 32:
        raise RuntimeError(f'a framebuffer of {bits} bits a pixel is not known here')
    if way.run('cat /dev/fb0', pixels, sys.stderr.buffer, timeout=timeout):
        raise RuntimeError('the framebuffer cannot be read')
    Path(target).write_bytes(png(width, height, stride, pixels.getvalue()))
    print(f'{target}: {width}x{height}')


def sha256(way, path, size, timeout):
    out = io.BytesIO()
    way.run(f'head -c {size} {quote(path)} | sha256sum', out, sys.stderr.buffer, timeout=timeout)
    return out.getvalue().split()[0].decode() if out.getvalue() else ''


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--tablet', metavar='ADDRESS', help='the tablet with this address on its USB network')
    p.add_argument('--serial', metavar='NUMBER', help='the tablet with this serial number')
    p.add_argument('--port', help='its serial port')
    p.add_argument('--serial-only', action='store_true', help='leave the network as it is and use the serial port')
    p.add_argument('--timeout', type=float, default=180, metavar='SECONDS', help='for the command or the copy (180)')
    actions = p.add_subparsers(dest='action', required=True)
    action = actions.add_parser('run')
    action.add_argument('-i', '--stdin', action='store_true')
    action.add_argument('command')
    action = actions.add_parser('push')
    action.add_argument('local', type=Path)
    action.add_argument('remote')
    action = actions.add_parser('pull')
    action.add_argument('remote')
    action.add_argument('local', type=Path)
    actions.add_parser('screen').add_argument('target', type=Path)
    actions.add_parser('net')
    args = p.parse_args()
    try:
        # The transport's progress lines are not the command's output.
        with contextlib.redirect_stdout(sys.stderr):
            way = tablet(args)
        if args.action == 'run':
            return way.run(args.command, sys.stdout.buffer, sys.stderr.buffer, sys.stdin.buffer if args.stdin else None, args.timeout)
        if args.action == 'net':
            if isinstance(way, Line):
                return 1
            print(way.address)
        elif args.action == 'screen':
            screen(way, args.target, args.timeout)
        elif args.action == 'pull':
            with contextlib.redirect_stdout(sys.stderr):
                way.pull(args.remote, args.local, args.timeout)
        else:
            with contextlib.redirect_stdout(sys.stderr):
                way.push(args.local, args.remote, args.timeout)
            with args.local.open('rb') as f:
                want = hashlib.file_digest(f, 'sha256').hexdigest()
            if sha256(way, args.remote, args.local.stat().st_size, args.timeout) != want:
                raise RuntimeError(f'{args.remote} on the tablet differs from {args.local}')
        return 0
    except (Gone, TimeoutError, ConnectionError) as error:
        print(f'maint-shell: {error}', file=sys.stderr)
        return 125
    except (RuntimeError, OSError) as error:
        # macOS puts the serial number in the port's name.
        hidden = isinstance(error, OSError) and str(error.filename or '').startswith('/dev/')
        print(f'maint-shell: {f"the serial port: {error.strerror}" if hidden else error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
