#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of usb-console.py's --wait-seconds: main() itself on a fake USB tree and a fake clock (no ioreg, no device, no
sleeping). A run that starts while the tablet still sits in ABL keeps polling the gadget list until its serial shows up and the
capture starts; nothing to open within S seconds (no gadget, another unit only, or a gadget without its port node): exit 1 with
a message that says how long it waited and what is attached; without --wait-seconds the --serial miss ends the run at once
with the same message and exit code as before (one look, no sleep; --list too); the refusal waiting cannot cure (two tablets,
no --serial) stays at once; a port another process owns is never opened by a second reader; and the wait after a disconnect
is a fresh S, still bounded.

python3 tooling/native/test-usb-console-wait.py
"""
import errno
import importlib.util
import io
import os
import select
import sys
import tempfile
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('usb_console', Path(__file__).resolve().parent / 'usb-console.py')
uc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(uc)

failures = []
TMP = tempfile.TemporaryDirectory()
OTHER, WANTED = Path(TMP.name) / 'cu.other', Path(TMP.name) / 'cu.wanted'   # the two units' port-0 callout nodes
for node in (OTHER, WANTED):
    node.touch()
NOTYET = Path(TMP.name) / 'cu.notyet'   # a callout path macOS has not made yet
HEX1, HEX2 = '0A0B00C3', '0C0D0093'   # the fixture units of test-usb-console.py
CONSOLE = b'[    0.100000] piano: console up\n'
WAITING = '[usb-console] waiting for the tablet ...'
runs = 0


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        failures.append(what)


def gadget(serial, node):
    """A fake ioreg IOUSBHostDevice whose kernel console interface has `node` for its callout device (as test-usb-console.py)."""
    return {'IOObjectClass': 'IOUSBHostDevice', 'kUSBProductString': uc.PRODUCT, 'kUSBSerialNumberString': serial,
            'IORegistryEntryChildren': [{'IOObjectClass': 'IOUSBHostInterface', 'kUSBString': 'piano kernel console',
                                         'IOCalloutDevice': str(node)}]}


pad1, pad2 = gadget('PIANO' + HEX1, OTHER), gadget('PIANO' + HEX2, WANTED)


class Clock:
    """time as usb-console.py sees it: monotonic() reads a counter, sleep() and every select() advance it, nothing really waits."""

    def __init__(self):
        self.start, self.now = 1000.0, 1000.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds

    def time(self):
        return 1_700_000_000.0 + self.now


class Bus:
    """The USB tree per look (find_gadgets): one gadget list per poll, the last one repeats, and how many looks there were."""

    def __init__(self, lists):
        self.lists, self.polls = lists, 0

    def find_gadgets(self):
        self.polls += 1
        return self.lists[min(self.polls, len(self.lists)) - 1]


class Port:
    """What open_port() hands main(): the read end of a pipe that already holds the console's bytes. eof: the port drops after
    them (the tablet rebooted). owned: another process owns that node and macOS refuses its opens; any other node (the tty.*
    twin of the same modem) would open, which is the second reader the tool must never make."""

    def __init__(self, eof=False, owned=None):
        self.eof, self.owned, self.attempts, self.paths, self.held = eof, owned, 0, [], []

    def open_port(self, path):
        self.attempts += 1
        if not os.path.exists(path):
            raise OSError(errno.ENOENT, 'No such file or directory')   # as the OS would: the node was never made
        if path == self.owned:
            raise OSError(errno.EBUSY, 'Resource busy')
        read, write = os.pipe()
        os.write(write, CONSOLE)
        if self.eof:
            os.close(write)
        else:
            self.held.append(write)
        self.paths.append(path)
        return read

    def release(self):
        for write in self.held:
            os.close(write)


def console(bus, port, *argv):
    """One usb-console.py run on the fake bus: (code, stdout bytes, stderr text, the log's bytes, the log's path, fake seconds)."""
    global runs
    runs += 1
    clock, out, err = Clock(), io.TextIOWrapper(io.BytesIO(), encoding='utf-8'), io.StringIO()
    log_dir = Path(TMP.name) / f'run{runs}'

    def charged(fds, writes, errors, timeout):
        clock.now += timeout   # the select is real (the pipe's bytes and its EOF are); its timeout is what it costs the clock
        return select.select(fds, writes, errors, 0)

    with ExitStack() as stack:
        stack.enter_context(patch.object(uc, 'find_gadgets', bus.find_gadgets))
        stack.enter_context(patch.object(uc, 'describe_gadgets', lambda: ['gadget 1209:0001 (the fake bus)']))   # --list's own ioreg look
        stack.enter_context(patch.object(uc, 'find_networks', lambda: []))                                      # --list's ifconfig look
        stack.enter_context(patch.object(uc, 'open_port', port.open_port))
        stack.enter_context(patch.object(uc, 'time', clock))
        stack.enter_context(patch.object(uc, 'select', SimpleNamespace(select=charged)))
        stack.enter_context(patch.object(sys, 'argv', ['usb-console.py', '--log-dir', str(log_dir), *argv]))
        stack.enter_context(redirect_stdout(out))
        stack.enter_context(redirect_stderr(err))
        try:
            code = uc.main()
        except SystemExit as e:
            code = e.code
    port.release()
    written = sorted(log_dir.glob('*-port0.txt'))
    path = written[0] if written else None   # none: the run ended before it got as far as its log (a usage error)
    return code, out.buffer.getvalue(), err.getvalue(), path.read_bytes() if path else b'', path, clock.now - clock.start


def lines(err):
    """stderr without its first line (the log's path, stamped with the time of the run)."""
    return err.splitlines()[1:]


# 1. The shape of the missed soaks: the run starts while the wanted tablet sits in ABL and the other unit is on the bus.
bus, port = Bus([[], [pad1], [pad1], [pad2]]), Port()
code, out, err, log, _, secs = console(bus, port, '--serial', HEX2, '--capture', '5', '--wait-seconds', '20')
check(code == 0 and bus.polls == 4 and port.paths == [str(WANTED)],
      f'polled on (3 looks without the serial, the 4th found it) and attached that port only: rc {code}, {bus.polls} looks, '
      f'opened {[Path(p).name for p in port.paths]}')
check(lines(err) == [WAITING, f'[usb-console] connected: {WANTED}'], f'said it was waiting, then connected: {lines(err)}')
check(out == CONSOLE and log == CONSOLE, 'the capture started: the console bytes are on stdout and in the log')
check(secs == 5.0, f'the capture\'s 5 s count from the launch, as before: the 1.5 s of misses are inside them ({secs} s)')

# 2. Nothing to open within S: exit 1, after S and not at the capture's end, saying how long it waited and what is attached.
bus, port = Bus([[]]), Port()
code, out, err, log, _, secs = console(bus, port, '--serial', HEX2, '--capture', '300', '--wait-seconds', '20')
check(code == 1, f'no gadget at all in 20 s: exit 1 (rc {code})')
check(lines(err) == [WAITING, f'[usb-console] waited 20 s (--wait-seconds): no gadget with serial {HEX2} (attached: none)'],
      f'the message names the wait, the serial and the empty bus: {lines(err)}')
check(20 <= secs < 21 and 40 <= bus.polls <= 42, f'a look every 0.5 s for the 20 s, then the last look for the message ({secs} s, {bus.polls} looks)')
check(port.attempts == 0 and log == b'', 'nothing was opened, nothing was captured')

# 3. The same with the other unit on the bus all along: it is named, and never taken.
bus, port = Bus([[pad1]]), Port()
code, out, err, log, _, secs = console(bus, port, '--serial', HEX2, '--capture', '300', '--wait-seconds', '20')
check(code == 1 and lines(err)[-1] == f'[usb-console] waited 20 s (--wait-seconds): no gadget with serial {HEX2} (attached: PIANO{HEX1})',
      f'the other unit is named in the message: {lines(err)[-1]}')
check(port.attempts == 0, 'the other tablet is never opened while waiting for the named one')

# 4. Without --serial the wait is bounded the same way.
bus, port = Bus([[]]), Port()
code, out, err, log, _, secs = console(bus, port, '--capture', '300', '--wait-seconds', '20')
check(code == 1 and lines(err)[-1] == '[usb-console] waited 20 s (--wait-seconds): no piano gadget attached',
      f'no --serial, nothing attached in 20 s: exit 1, {lines(err)[-1]!r}')

# 5. In the USB tree but not openable yet (macOS has not made the /dev/cu.* node): waited for like a missing gadget, never opened.
bus, port = Bus([[gadget('PIANO' + HEX2, NOTYET)]]), Port()
code, out, err, log, _, secs = console(bus, port, '--serial', HEX2, '--capture', '300', '--wait-seconds', '3')
check(code == 1 and secs == 3.0 and port.attempts == 0,
      f'a listed gadget without its port node: exit 1 after 3 s, no open tried (rc {code}, {secs} s, {port.attempts} opens)')
check(lines(err)[-1] == f'[usb-console] waited 3 s (--wait-seconds): gadget PIANO{HEX2} is attached, but macOS made no serial port 0 of it',
      f'the message says which: {lines(err)[-1]}')
bus, port = Bus([[gadget('', NOTYET)]]), Port()
code, out, err, log, _, secs = console(bus, port, '--capture', '300', '--wait-seconds', '3')
check(code == 1 and lines(err)[-1] == '[usb-console] waited 3 s (--wait-seconds): gadget without a serial is attached, '
                                        'but macOS made no serial port 0 of it',
      f'the legacy gadget without a serial string is named too: {lines(err)[-1]}')

# 6. Without --wait-seconds nothing changed: the --serial miss ends the run at once, byte for byte.
bus, port = Bus([[pad1]]), Port()
code, out, err, log, path, secs = console(bus, port, '--serial', HEX2, '--capture', '300')
check(code == 1 and err == f'[usb-console] port 0, log {path}\n[usb-console] no gadget with serial {HEX2} (attached: PIANO{HEX1})\n',
      f'no --wait-seconds: the old exit code and the old message, nothing else (rc {code}, {err!r})')
check(bus.polls == 1 and secs == 0 and port.attempts == 0, 'one look, no sleep, nothing opened')
bus, port = Bus([[]]), Port()
code, out, err, log, path, secs = console(bus, port, '--serial', HEX2, '--capture', '300')
check(code == 1 and err == f'[usb-console] port 0, log {path}\n[usb-console] no gadget with serial {HEX2} (attached: none)\n',
      f'no --wait-seconds, empty bus: the old message (rc {code}, {err!r})')

# 7. The refusal waiting cannot cure: two tablets and no --serial is still refused at once under --wait-seconds.
bus, port = Bus([[pad1, pad2]]), Port()
code, out, err, log, path, secs = console(bus, port, '--capture', '300', '--wait-seconds', '20')
check(code == 2 and err == f'[usb-console] port 0, log {path}\n[usb-console] pianos attached: PIANO{HEX1}, PIANO{HEX2}; '
                           f'name one with --serial <hex>\n',
      f'two tablets, no --serial, --wait-seconds given: refused at once with the list and exit 2 (rc {code}, {err!r})')
check(bus.polls == 1 and secs == 0, 'one look, no sleep')

# 8. --list is a snapshot: its --serial miss ends the run at once, --wait-seconds or not, and nothing is logged.
bus, port = Bus([[pad1]]), Port()
code, out, err, log, path, secs = console(bus, port, '--list', '--serial', HEX2, '--wait-seconds', '20')
check(code == 1 and err == f'[usb-console] no gadget with serial {HEX2} (attached: PIANO{HEX1})\n' and path is None
      and bus.polls == 1 and secs == 0,
      f'--list does not wait: the old message and exit code (rc {code}, {bus.polls} look, {secs} s)')

# 9. One owner per port: a node another process owns is retried on its own, never opened elsewhere (no second reader on the
#     node's tty.* twin), and it is not a miss.
bus, port = Bus([[pad2]]), Port(owned=str(WANTED))
code, out, err, log, path, secs = console(bus, port, '--serial', HEX2, '--capture', '5', '--wait-seconds', '2')
check(port.attempts == 5 and port.paths == [], f'five opens tried on the one owned node in 5 s, none elsewhere ({port.attempts} attempts)')
check('connected:' not in err and 'waited' not in err and log == b'' and out == b'',
      'no second reader: nothing connected, nothing captured, the busy port is not a wait that can run out')
check(err.count(f'[usb-console] {WANTED}: [Errno 16] Resource busy') == 5, f'each refusal is reported as before: {lines(err)[:2]}')

# 10. Reboots inside one capture: every wait after a disconnect is a fresh S, so the gaps do not add up.
bus, port = Bus([[pad2], [], [pad2], [], [pad2], [], [pad2], [], [pad2]]), Port(eof=True)
code, out, err, log, _, secs = console(bus, port, '--serial', HEX2, '--capture', '6', '--wait-seconds', '1')
check(code == 0 and port.paths == [str(WANTED)] * 4 and secs == 6.0,
      f'attached, dropped, attached again ...: every gap of 0.5 s waited out, the capture ran its 6 s (rc {code}, {len(port.paths)} opens, {secs} s)')
check('waited' not in err and err.count('waiting again') == 4, f'no wait ran out across four disconnects: {lines(err)[:4]}')

# 11. ... and a fresh S is still a bound: after a disconnect the gadget that does not come back ends the run.
bus, port = Bus([[pad2], []]), Port(eof=True)
code, out, err, log, _, secs = console(bus, port, '--serial', HEX2, '--capture', '300', '--wait-seconds', '1')
check(code == 1 and secs == 2.0 and port.paths == [str(WANTED)],
      f'gone after its first drop: exit 1 one second later, not at the capture\'s end (rc {code}, {secs} s)')
check(lines(err)[-3:] == ['[usb-console] disconnected (end of file); waiting again', WAITING,
                          f'[usb-console] waited 1 s (--wait-seconds): no gadget with serial {HEX2} (attached: none)'],
      f'the message follows the disconnect and the new wait: {lines(err)[-3:]}')

# 12. S = 0 is no wait at all: the first miss ends the run, without a sleep.
bus, port = Bus([[], [pad2]]), Port()
code, out, err, log, _, secs = console(bus, port, '--serial', HEX2, '--capture', '300', '--wait-seconds', '0')
check(code == 1 and secs == 0 and bus.polls == 2, f'--wait-seconds 0: exit 1 at the first look (rc {code}, {secs} s, {bus.polls} looks)')

TMP.cleanup()
print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
sys.exit(1 if failures else 0)
