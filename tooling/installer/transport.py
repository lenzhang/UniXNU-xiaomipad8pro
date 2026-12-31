# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/transport.py (adapted; NOTICE-full-serial-1227.md).
"""POSIX USB ACM transport: a computer's side of the installer's shell and of the bootloader. The installer on the tablet has the same
interface in local.py. Python standard library only."""
import base64
import binascii
from collections import deque
import glob
import grp
import gzip
import os
from pathlib import Path
import plistlib
import re
import secrets
import select
import shlex
import subprocess
import sys
import termios
import time
import tty
from xml.parsers.expat import ExpatError
import zlib


RULE = '70-unixnu-piano-installer.rules'
RULE_DIRS = ('/etc/udev/rules.d', '/usr/lib/udev/rules.d', '/lib/udev/rules.d')
RULE_HELP = (f'  sudo install -m 644 tooling/installer/{RULE} /etc/udev/rules.d/\n'
             '  sudo udevadm control --reload')
ACCESS_HELP = 'This user cannot open the installer USB serial port. Install the udev rule once, then retry:\n' + RULE_HELP
MODEM_HELP = ('ModemManager is running and would type AT commands into the installer shell. Install the current\n'
              'udev rule, which keeps it away from the tablet, then retry:\n' + RULE_HELP)
# Raw bytes per transfer command. Each command starts a few processes on the tablet, about a second in all
# for a 200 MB payload at this size, and one piece still crosses a slow link well within the reply timeout.
CHUNK = 4 << 20
# How often a piece is asked for before the link counts as broken.
TRIES = 5
PRODUCT = 'Piano RAM installer'   # init's and maintenance/usb-diag's
IOREG_PAUSE = 0.5   # seconds before ioreg is asked again


def quote(value):
    return shlex.quote(str(value))


def progress(verb, before, done, size):
    """One log line per tenth of a transfer."""
    if done * 10 // size > before * 10 // size:
        print(f'SERIAL {verb} {done * 100 // size}% ({done} of {size} bytes)', flush=True)


def intact(ask, size, what):
    """The SIZE bytes, at most CHUNK, that the command run by ASK() read on the tablet and piped into gzip and base64.
    gzip's CRC and the size show a reply that lost bytes on the way, and only that one is asked for again."""
    for _ in range(TRIES):
        encoded = ask()
        try:
            data = gzip.decompress(base64.b64decode(encoded))
            if len(data) == size:
                return data
            error = f'{len(data)} bytes instead of {size}'
        except (binascii.Error, EOFError, OSError, zlib.error) as damage:
            error = damage
        print(f'SERIAL {what}: damaged reply ({error})', flush=True)
    raise RuntimeError(f'{what} failed {TRIES} times: {error}')


def preflight():
    """Stop before booting the tablet when the serial port would be refused or disturbed on Linux."""
    if sys.platform != 'linux':
        return
    rules = [Path(d, RULE) for d in RULE_DIRS if Path(d, RULE).exists()]
    if modem_manager_running():
        if not any('ID_MM_DEVICE_IGNORE' in r.read_text() for r in rules):
            raise PermissionError(MODEM_HELP)
    if os.geteuid() == 0 or rules:
        return
    try:
        dialout = grp.getgrnam('dialout').gr_gid
    except KeyError:
        return
    if dialout not in os.getgroups():
        raise PermissionError(ACCESS_HELP)


def modem_manager_running():
    """True when a ModemManager process exists (it probes every new ACM port)."""
    for status in Path('/proc').glob('[0-9]*/comm'):
        try:
            if status.read_text().strip() == 'ModemManager':
                return True
        except OSError:
            continue
    return False


def usb_serial(tty):
    """USB serial number of the device behind a Linux tty, or None."""
    try:
        return Path('/sys/class/tty', tty, 'device', '..', 'serial').read_text().strip()
    except OSError:
        return None


def macos_usb_ports():
    """(USB serial number, product name, callout) of every USB serial port, each of the nearest USB device above it."""
    hint = 'Select the installer serial port with --port'
    # Include USB subclasses when walking through hubs to the device owning each callout.
    command = ['/usr/sbin/ioreg', '-alir', '-c', 'IOUSBHostDevice']
    for last in (False, False, True):
        try:
            output = subprocess.check_output(command, stderr=subprocess.PIPE)
            roots = plistlib.loads(output) if output else []
            if not isinstance(roots, list):
                raise plistlib.InvalidFileException('expected a list of USB devices')
            break
        except (OSError, subprocess.CalledProcessError) as error:
            detail = str(error)
            if isinstance(error, subprocess.CalledProcessError) and error.stderr:
                detail = error.stderr.decode(errors='replace').strip() or detail
        except (ExpatError, ValueError) as error:
            detail = f'invalid plist ({error})'
        # ioreg walks the live registry, and gives up ("can't obtain child") when a device, such as a camera, changes under it.
        if last:
            raise RuntimeError(f'ioreg: {detail}. {hint}')
        time.sleep(IOREG_PAUSE)

    ports = []
    pending = [(root, None, None) for root in roots]
    while pending:
        entry, serial, product = pending.pop()
        if 'IOUSBHostDevice' in entry['IOObjectInheritance']:
            serial = entry.get('USB Serial Number', entry.get('kUSBSerialNumberString'))
            product = entry.get('USB Product Name', entry.get('kUSBProductString'))
        if 'IOCalloutDevice' in entry:
            ports.append((serial, product, entry['IOCalloutDevice']))
        pending.extend((child, serial, product) for child in entry.get('IORegistryEntryChildren', ()))
    return ports


def macos_serial_ports(serial):
    """Callouts whose nearest USB device reports the requested serial number."""
    try:
        return {port for owner, _, port in macos_usb_ports() if owner == serial}
    except RuntimeError:
        # macOS names a callout by the USB serial number and one digit for the interface.
        name = re.compile(re.escape(f'/dev/cu.usbmodem{serial}') + r'\d', re.I)
        if ports := {port for port in glob.glob('/dev/cu.usbmodem*') if name.fullmatch(port)}:
            return ports
        raise


def installers():
    """{USB serial number: serial port} of the tablets in the RAM installer that this computer sees."""
    if sys.platform == 'darwin':
        found = macos_usb_ports() if glob.glob('/dev/cu.usbmodem*') else []
    else:
        found = []
        for port in installer_ports():
            try:
                product = Path('/sys/class/tty', Path(port).name, 'device', '..', 'product').read_text().strip()
            except OSError:
                continue
            found.append((usb_serial(Path(port).name), product, port))
    return {serial or '': port for serial, product, port in found if product == PRODUCT}


UDEV = Path('/run/udev/control')  # present while udevd runs: ports are offered once udev is done with them


def installer_ports(serial=None):
    """Ports the RAM installer of tablet `serial` may be on. Its gadget reports the tablet serial number
    (maintenance/usb-diag), which leaves out other ACM devices, such as the macOS debug gadget that
    the installed system brings up on the same tablet."""
    linux = [p for p in glob.glob('/dev/ttyACM*') if serial is None or usb_serial(Path(p).name) == serial]
    if linux and UDEV.exists():
        # udev makes a node's /dev/serial/by-id link after its rules have set the node's group and mode
        # (70-unixnu-piano-installer.rules); before that the node is root's alone and opening it fails.
        done = {os.path.realpath(link) for link in glob.glob('/dev/serial/by-id/*')}
        linux = [p for p in linux if p in done]
    macos = glob.glob('/dev/cu.usbmodem*')
    if macos and serial is not None:
        matches = macos_serial_ports(serial)
        macos = [p for p in macos if p in matches]
    return linux + macos


class Serial:
    def __init__(self, path=None, timeout=120, serial=None):
        deadline = time.monotonic() + timeout
        while True:
            unknown = None
            try:
                paths = [path] if path else installer_ports(serial)
            except RuntimeError as error:
                paths, unknown = [], error   # the registry may answer the next time
            paths = [p for p in paths if Path(p).exists()]
            if len(paths) > 1:
                raise ValueError('Multiple serial devices; select one with --port')
            if paths:
                break
            if time.monotonic() >= deadline:
                raise unknown or TimeoutError('Installer USB serial did not appear')
            time.sleep(1)
        try:
            self.fd = os.open(paths[0], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except PermissionError:
            raise PermissionError(ACCESS_HELP) from None
        tty.setraw(self.fd)
        settings = termios.tcgetattr(self.fd)
        settings[4] = settings[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, settings)
        self.partial = b''
        self.lines = deque()
        self.sequence = 0
        # The maintenance environment outlives the process that drives it: the next one opens the port of the same server,
        # which may still be answering a command of the last. Each open names its commands apart from any earlier one's.
        self.session = secrets.randbits(32)

    def close(self):
        os.close(self.fd)

    def write(self, data, deadline):
        view = memoryview(data)
        while view:
            if not select.select([], [self.fd], [], max(0, deadline - time.monotonic()))[1]:
                raise TimeoutError('Serial write timed out')
            view = view[os.write(self.fd, view):]

    def line(self, deadline):
        while not self.lines:
            if not select.select([self.fd], [], [], max(0, deadline - time.monotonic()))[0]:
                raise TimeoutError('Serial response timed out')
            chunk = os.read(self.fd, 1 << 20)
            if not chunk:
                raise ConnectionError('Installer serial disconnected')
            *complete, self.partial = (self.partial + chunk).split(b'\n')
            self.lines.extend(complete)
        return self.lines.popleft().rstrip(b'\r')

    def settle(self, deadline):
        """Wait until the server takes this open's commands. A host that stopped in the middle of an upload left its reader
        waiting for the rest of a line: the newline here ends that, but the reader takes what follows in the same read with
        it. That command's END says so, and the empty command is sent again."""
        token = f'I{self.session}-0'
        probe = f'\n{token} :\n'.encode()
        self.write(probe, deadline)
        while (line := self.line(deadline)) != f'END {token} 0'.encode():
            if line.startswith(b'END I'):
                self.write(probe, deadline)

    def run(self, command, timeout=180, label=None, data=None, quiet=False):
        """Run one shell command on the tablet. With data, the command prints READY and then reads the data from
        its standard input: nothing follows the command line until the shell has passed it on, as a shell may
        read ahead of the line it was asked for."""
        self.sequence += 1
        token = f'I{self.session}-{self.sequence}'
        if not quiet:
            print('SERIAL ' + (label or command), flush=True)
        deadline = time.monotonic() + timeout
        if self.sequence == 1:
            self.settle(deadline)
        self.write((token + ' ' + command + '\n').encode(), deadline)
        output = bytearray()
        started = False
        while True:
            line = self.line(deadline)
            if line == f'BEGIN {token}'.encode():
                started = True
                continue
            if not started:
                continue
            if data is not None and line == b'READY':
                self.write(data, deadline)
                data = None
                continue
            if line.startswith(f'END {token} '.encode()):
                if int(line.split()[-1]):
                    raise RuntimeError(output.decode(errors='replace'))
                # Replies are text, but some carry logs, such as the last boot's console, with stray bytes.
                return output.decode(errors='replace').strip()
            output += line + b'\n'

    def read(self, remote, start, size):
        """The SIZE bytes, at most CHUNK, of a tablet file or partition from byte START, a multiple of 4096."""
        # A sysfs file gives at most a page per read, so dd counts pages.
        command = (f'dd if={quote(remote)} bs=4096 skip={start // 4096} count={(size + 4095) // 4096} 2>/dev/null | '
                   'gzip | base64')
        return intact(lambda: self.run(command, quiet=True), size, f'Download of {remote} at byte {start}')

    def download(self, remote, local):
        """Copy a tablet file or partition to the host in CHUNK pieces, one command each as in upload: a single reply for a
        whole partition is a stream of tens of seconds, and one byte lost in it costs all of it. The caller checks the
        whole file's digest on the tablet."""
        size = int(self.run(f'wc -c <{quote(remote)}', quiet=True))
        print(f'SERIAL download {remote} -> {local} ({size} bytes)', flush=True)
        with Path(local).open('xb') as stream:
            for start in range(0, size, CHUNK):
                done = stream.write(self.read(remote, start, min(CHUNK, size - start)))
                progress('download', start, start + done, size)
            stream.flush()
            os.fsync(stream.fileno())

    def upload(self, local, remote):
        """Stream a host file to the tablet in CHUNK pieces, each compressed and base64 encoded. One command per piece reads
        exactly the line sent after its READY (head -n 1), so there is one exchange per piece, and a host that stops in the
        middle leaves a line that the next host ends (settle). The text has no spaces: should a reader stop early,
        what the shell reads of the rest as a command line has no command in it. The caller checks the whole file's digest
        on the tablet."""
        size = Path(local).stat().st_size
        print(f'SERIAL upload {local} -> {remote} ({size} bytes)', flush=True)
        self.run(f': > {quote(remote)}', quiet=True)
        sent = 0
        with Path(local).open('rb') as stream:
            while chunk := stream.read(CHUNK):
                text = base64.b64encode(gzip.compress(chunk, compresslevel=1, mtime=0)) + b'\n'
                self.run(f"printf 'READY\\n'; head -n 1 | base64 -d | gunzip -c >> {quote(remote)}",
                         data=text, quiet=True)
                sent += len(chunk)
                progress('upload', sent - len(chunk), sent, size)

    def reboot_bootloader(self):
        # ACK before reboot; do not require a reply over a disappearing USB link.
        self.run('sync; (sleep 1; reboot-bootloader) >/dev/null 2>&1 &')


class Fastboot:
    def __init__(self, serial, executable='fastboot'):
        self.base = [executable, '-s', serial]

    def run(self, *args):
        command = [*self.base, *map(str, args)]
        print('HOST ' + shlex.join(command), flush=True)
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=1800 if 'flash' in args else 120)
        # Print before raising: the bootloader's reason for a refusal is only in this output.
        print(result.stdout.strip(), flush=True)
        result.check_returncode()
        return result.stdout

    def variable(self, name):
        import re
        out = self.run('getvar', name)
        match = re.search(r'(?:^|\s)' + re.escape(name) + r':\s*(\S+)', out)
        if not match:
            raise RuntimeError('Missing fastboot variable ' + name)
        return match[1]

    def flash(self, name, path):
        self.run('-S', '256M', 'flash', name, path)
