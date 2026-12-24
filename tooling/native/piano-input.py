#!/usr/bin/env python3
"""Keyboard and mouse input from this Mac into native macOS on piano, through PianoDwc3's input port (docs/drivers/usb-device-debug.md
section 12; the tablet boots with piano-usb=2 piano-usb-hid=1).

  piano-input.py type "text" [--enter]      type text on the US layout (shift for capitals and symbols)
  piano-input.py type --secret [--enter]    read the text without echo (a password: not in argv, shell history or ps)
  piano-input.py type --stdin [--enter]     read it from stdin (one trailing newline dropped)
  piano-input.py key return | tab | esc | up | cmd+space | shift+tab | ctrl+alt+f2 | volumeup ... [--repeat N]
  piano-input.py move DX DY [--steps N]     relative pointer motion (positive: right, down)
  piano-input.py click [left|right|middle] [--double]
  piano-input.py scroll DY [DX]             wheel notches (positive: up / right; macOS may invert with natural scrolling)
  piano-input.py drag DX DY [--steps N] [--rate HZ]   paced left-button drag (default 120 movement reports/s)
  piano-input.py release | status | keys    release everything; the tablet's counters; the key names
  piano-input.py raw "K 0 4"                one protocol line (package/PianoDwc3/HidInput.h)

Typed text is never printed, logged or written anywhere: only counts are. Only the Python standard library; the port is found as
usb-console.py finds the others (the interface "piano input"), --device overrides. Commands normally wait for the tablet's "ok"
(--no-ack: send blind; --delay MS between ordinary reports, default 8). Drag movement writes are paced independently of replies, by a
real-time thread. A drag prints the rate it reached and how many reports left late, and a second line "drag: SLOW ..." when that rate
is more than 10 % below the asked one, or "drag: LATE ..." when more than 5 % of the reports were a period or more late (they are caught
up in a burst, so the rate alone does not show it): such a run measured this Mac, not the tablet. The exit status stays 0; the caller decides.
"""
import argparse
import ctypes
import getpass
import importlib.util
import math
import os
import select
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
PORT = 2
DRAG_RATE = 120
SLOW_SHARE = 0.10          # an achieved rate this much below the asked one is reported as slow
LATE_SHARE = 0.05          # more late reports than this are reported as well (the app sweep's limit for VOID)
SLEEP_GUARD_NS = 120_000_000   # an ordinary thread: macOS can stretch an 8 ms sleep to 40-50 ms under load, so the last 120 ms are spent on the clock
RT_GUARD_NS = 600_000          # a real-time thread wakes on time and must sleep between reports (one that only spins is demoted)

# ------------------------------------------------------------------------------------------------------------ the US layout
MODIFIERS = {'ctrl': 0x01, 'control': 0x01, 'shift': 0x02, 'alt': 0x04, 'option': 0x04, 'opt': 0x04, 'cmd': 0x08, 'command': 0x08,
             'gui': 0x08, 'meta': 0x08, 'rctrl': 0x10, 'rshift': 0x20, 'ralt': 0x40, 'roption': 0x40, 'rcmd': 0x80}
SHIFT = 0x02
US = {}   # character -> (usage, shift)
for i, ch in enumerate('abcdefghijklmnopqrstuvwxyz'):
    US[ch] = (0x04 + i, False)
    US[ch.upper()] = (0x04 + i, True)
for i, (plain, shifted) in enumerate(zip('1234567890', '!@#$%^&*()')):
    US[plain] = (0x1e + i, False)
    US[shifted] = (0x1e + i, True)
for usage, plain, shifted in ((0x2d, '-', '_'), (0x2e, '=', '+'), (0x2f, '[', '{'), (0x30, ']', '}'), (0x31, '\\', '|'),
                              (0x33, ';', ':'), (0x34, "'", '"'), (0x35, '`', '~'), (0x36, ',', '<'), (0x37, '.', '>'), (0x38, '/', '?')):
    US[plain] = (usage, False)
    US[shifted] = (usage, True)
US[' '] = (0x2c, False)
US['\n'] = (0x28, False)
US['\t'] = (0x2b, False)
KEYS = {'return': 0x28, 'enter': 0x28, 'esc': 0x29, 'escape': 0x29, 'backspace': 0x2a, 'delete': 0x2a, 'tab': 0x2b, 'space': 0x2c,
        'capslock': 0x39, 'forwarddelete': 0x4c, 'del': 0x4c, 'insert': 0x49, 'home': 0x4a, 'pageup': 0x4b, 'end': 0x4d,
        'pagedown': 0x4e, 'right': 0x4f, 'left': 0x50, 'down': 0x51, 'up': 0x52, 'minus': 0x2d, 'equal': 0x2e, 'slash': 0x38,
        'comma': 0x36, 'period': 0x37, 'grave': 0x35, 'backslash': 0x31, 'semicolon': 0x33, 'quote': 0x34}
KEYS.update({f'f{n}': 0x3a + n - 1 for n in range(1, 13)})
CONSUMER = {'volumeup': 0xe9, 'volumedown': 0xea, 'mute': 0xe2, 'playpause': 0xcd, 'next': 0xb5, 'previous': 0xb6,
            'brightnessup': 0x6f, 'brightnessdown': 0x70}
BUTTONS = {'left': 1, 'right': 2, 'middle': 4}


class InputError(Exception):
    """A user error; its message never contains typed text."""


def keyboard_line(mods, *usages):
    return 'K ' + ' '.join(f'{v:x}' for v in (mods, *usages))


def press(mods, usage):
    """The reports of one key press: modifiers first, then the key, released in the opposite order."""
    if mods:
        return [keyboard_line(mods), keyboard_line(mods, usage), keyboard_line(mods), keyboard_line(0)]
    return [keyboard_line(0, usage), keyboard_line(0)]


def text_lines(text):
    missing = sum(1 for ch in text if ch not in US)
    if missing:
        raise InputError(f'{missing} of {len(text)} characters have no key on the US layout; nothing was typed')
    lines = []
    for ch in text:
        usage, shifted = US[ch]
        lines += press(SHIFT if shifted else 0, usage)
    return lines


def key_lines(spec):
    """'cmd+shift+3', 'return', 'a', '?', 'volumeup' -> protocol lines."""
    parts = spec.split('+') if spec != '+' else ['+']
    if len(parts) > 1 and parts[-1] == '':   # 'cmd++' : the plus key
        parts = parts[:-2] + ['+']
    *mods, name = parts
    bits = 0
    for m in mods:
        if m.lower() not in MODIFIERS:
            raise InputError(f'unknown modifier "{m}" (cmd, ctrl, alt/option, shift, rcmd, rctrl, ralt, rshift)')
        bits |= MODIFIERS[m.lower()]
    lower = name.lower()
    if lower in CONSUMER:
        if bits:
            raise InputError('consumer keys take no modifiers')
        return [f'C {CONSUMER[lower]:x}', 'C 0']
    if lower in KEYS:
        return press(bits, KEYS[lower])
    if lower in MODIFIERS and not mods:   # a modifier alone (e.g. "shift")
        return [keyboard_line(MODIFIERS[lower]), keyboard_line(0)]
    if len(name) == 1 and name in US:
        usage, shifted = US[name]
        return press(bits | (SHIFT if shifted else 0), usage)
    raise InputError(f'unknown key "{name}" (piano-input.py keys lists them)')


def split(total, limit):
    """total as steps of at most limit in size, same sign."""
    steps, sign, left = [], -1 if total < 0 else 1, abs(total)
    while left:
        step = min(left, limit)
        steps.append(sign * step)
        left -= step
    return steps


def move_lines(dx, dy, steps=1, buttons=0):
    steps = max(1, steps)
    lines = []
    for i in range(steps):   # an even spread over steps, each within the report's range
        sx = dx * (i + 1) // steps - dx * i // steps
        sy = dy * (i + 1) // steps - dy * i // steps
        xs, ys = split(sx, 32767), split(sy, 32767)
        for j in range(max(len(xs), len(ys), 1)):
            x = xs[j] if j < len(xs) else 0
            y = ys[j] if j < len(ys) else 0
            lines.append(f'P {buttons:x} {x} {y}')
    return lines


def click_lines(button='left', double=False):
    if button not in BUTTONS:
        raise InputError(f'unknown button "{button}" (left, right, middle)')
    once = [f'P {BUTTONS[button]:x} 0 0', 'P 0 0 0']
    return once + once if double else once


def scroll_lines(dy, dx=0):
    ys, xs = split(dy, 127), split(dx, 127)
    return [f'P 0 0 0 {ys[j] if j < len(ys) else 0} {xs[j] if j < len(xs) else 0}' for j in range(max(len(ys), len(xs), 1))]


def drag_lines(dx, dy, steps=10):
    return ['P 1 0 0'] + move_lines(dx, dy, steps, buttons=1) + ['P 0 0 0']


# ------------------------------------------------------------------------------------------------------------ pacing
class _Timebase(ctypes.Structure):
    _fields_ = [('numer', ctypes.c_uint32), ('denom', ctypes.c_uint32)]


class _TimeConstraint(ctypes.Structure):
    _fields_ = [('period', ctypes.c_uint32), ('computation', ctypes.c_uint32), ('constraint', ctypes.c_uint32), ('preemptible', ctypes.c_int32)]


def realtime(on, period_ns=1e9 / DRAG_RATE):
    """Make this thread real-time (True) or ordinary again (False); False = the system refused, the thread is as before.

    An ordinary thread of a background job is not scheduled often enough at a host load of 36-44, however it waits (up to 76 % of
    the 120/s reports a period or more late on 2026-12-23); the time-constraint policy had 0 of 480 late at the same load."""
    try:
        lib = ctypes.CDLL('/usr/lib/libSystem.B.dylib')
        lib.mach_thread_self.restype = ctypes.c_uint32
        thread = lib.mach_thread_self()
        if not on:
            return lib.thread_policy_set(thread, 1, ctypes.byref(ctypes.c_int32(1)), 1) == 0    # THREAD_EXTENDED_POLICY, timeshare
        base = _Timebase()
        lib.mach_timebase_info(ctypes.byref(base))
        spans = (period_ns, min(1e6, period_ns / 4), min(2e6, period_ns / 2))
        policy = _TimeConstraint(*(int(ns * base.denom / base.numer) for ns in spans), 1)
        return lib.thread_policy_set(thread, 2, ctypes.byref(policy), 4) == 0                   # THREAD_TIME_CONSTRAINT_POLICY
    except (OSError, AttributeError, ctypes.ArgumentError):
        return False


def warnings(stats):
    """Lines that say why a paced run judges the sending Mac and not the tablet; empty for a good run."""
    out = []
    if stats['slow']:
        share = 1 - stats['events_per_s'] / stats['asked_per_s']
        out.append(f"SLOW: {stats['events_per_s']:.1f} events/s is {share:.0%} below the asked {stats['asked_per_s']:g}/s")
    if stats['late_steps'] > LATE_SHARE * stats['events_sent']:
        out.append(f"LATE: {stats['late_steps']} of {stats['events_sent']} reports left a period or more late")
    return [f'{x}; this run measured the sending Mac, not the tablet' for x in out]


# ------------------------------------------------------------------------------------------------------------ the port
class Port:
    def __init__(self, path, ack=True, delay=0.008):
        console = load_console()
        self.fd = console.open_port(path)
        self.ack, self.delay, self.buffer = ack, delay, b''
        self.drain()

    def drain(self):
        while select.select([self.fd], [], [], 0)[0]:
            if not os.read(self.fd, 4096):
                break

    def reply(self, timeout=1.0):
        deadline = time.monotonic() + timeout
        while b'\n' not in self.buffer:
            left = deadline - time.monotonic()
            if not select.select([self.fd], [], [], max(0, left))[0]:
                return None
            data = os.read(self.fd, 4096)
            if not data:
                return None
            self.buffer += data
        line, self.buffer = self.buffer.split(b'\n', 1)
        return line.decode(errors='replace').strip()

    def _write(self, line):
        data = line.encode() + b'\n'
        deadline = time.monotonic() + 1.0
        while data:
            try:
                data = data[os.write(self.fd, data):]
            except BlockingIOError:
                if not select.select([], [self.fd], [], max(0, deadline - time.monotonic()))[1]:
                    raise InputError('input port not writable within 1 s')

    def send(self, line):
        self._write(line)
        answer = self.reply() if self.ack else 'ok'
        if answer is None:
            raise InputError('no answer from the tablet within 1 s (is it booted with piano-usb-hid=1? --no-ack sends blind)')
        if answer.startswith('err'):
            raise InputError(f'the tablet refused a command: {answer}')
        if self.delay:
            time.sleep(self.delay)
        return answer

    def send_paced(self, lines, rate=DRAG_RATE, *, clock=time.monotonic_ns, sleep=time.sleep, policy=realtime):
        """Write ordered movement reports on monotonic deadlines and collect replies without a round trip per write.

        Count a step as late when its write completes at least one period past its deadline (worst_late_ms: the largest delay).
        The first-to-last write span measures host pacing, excluding the final acknowledgement drain.
        slow = the achieved rate is more than 10 % below the asked one. Nothing is raised for it: the caller decides.
        """
        if not math.isfinite(rate) or rate <= 0:
            raise InputError('drag rate must be a positive finite number')
        period_ns = 1e9 / rate
        first = last = None
        sent = late = pending = worst = 0
        error = None
        on_time = policy(True, period_ns)
        guard = RT_GUARD_NS if on_time else SLEEP_GUARD_NS
        try:
            deadline = clock()
            for line in lines:
                left = deadline - clock()
                if left > guard:
                    sleep((left - guard) / 1e9)
                while clock() < deadline:
                    pass
                self._write(line)
                last = clock()
                if first is None:
                    first = last
                    deadline = first
                sent += 1
                worst = max(worst, last - deadline)
                if last >= deadline + period_ns:
                    late += 1
                # Keep the original schedule after a scheduling pause. Late reports are sent in order.
                deadline += period_ns
                if self.ack:
                    pending += 1
                    while pending and (answer := self.reply(timeout=0)) is not None:
                        pending -= 1
                        if answer.startswith('err') and error is None:
                            error = answer
                else:
                    self.drain()
        finally:
            if on_time:
                policy(False, period_ns)
        for _ in range(pending):
            answer = self.reply()
            if answer is None:
                raise InputError('timed out waiting for drag acknowledgements')
            if answer.startswith('err') and error is None:
                error = answer
        if error is not None:
            raise InputError(f'the tablet refused a command: {error}')
        span_s = (last - first) / 1e9 if sent > 1 else 0.0
        achieved = (sent - 1) / span_s if span_s else 0.0
        return dict(events_sent=sent, span_s=span_s, events_per_s=achieved, asked_per_s=rate, slow=bool(span_s) and achieved < (1 - SLOW_SHARE) * rate,
                    late_steps=late, worst_late_ms=worst / 1e6, realtime=on_time, first_sent_ns=first, last_sent_ns=last)

    def close(self):
        os.close(self.fd)


def load_console():
    spec = importlib.util.spec_from_file_location('usb_console', HERE / 'usb-console.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def find_port():
    ports = load_console().find_ports()
    if PORT not in ports:
        raise InputError('no "piano input" port on this Mac (usb-console.py --list; the tablet needs piano-usb=2 piano-usb-hid=1)')
    return ports[PORT]


def run(port, lines):
    for line in lines:
        port.send(line)
    return len(lines)


def main(argv=None):
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('--device', help='the input port\'s /dev/cu.* node instead of the ioreg lookup')
    a.add_argument('--no-ack', action='store_true', help='do not wait for the tablet\'s answers')
    a.add_argument('--delay', type=float, default=8, help='milliseconds between reports (default 8)')
    sub = a.add_subparsers(dest='command', required=True)
    t = sub.add_parser('type')
    t.add_argument('text', nargs='?')
    t.add_argument('--secret', action='store_true', help='read the text without echo')
    t.add_argument('--stdin', action='store_true', help='read the text from stdin')
    t.add_argument('--enter', action='store_true', help='press Return afterwards')
    k = sub.add_parser('key')
    k.add_argument('name')
    k.add_argument('--repeat', type=int, default=1)
    m = sub.add_parser('move')
    m.add_argument('dx', type=int)
    m.add_argument('dy', type=int)
    m.add_argument('--steps', type=int, default=1)
    c = sub.add_parser('click')
    c.add_argument('button', nargs='?', default='left')
    c.add_argument('--double', action='store_true')
    s = sub.add_parser('scroll')
    s.add_argument('dy', type=int)
    s.add_argument('dx', type=int, nargs='?', default=0)
    d = sub.add_parser('drag')
    d.add_argument('dx', type=int)
    d.add_argument('dy', type=int)
    d.add_argument('--steps', type=int, default=10)
    d.add_argument('--rate', type=float, default=DRAG_RATE, help='movement reports per second (default 120)')
    sub.add_parser('release')
    sub.add_parser('status')
    sub.add_parser('keys')
    r = sub.add_parser('raw')
    r.add_argument('line')
    args = a.parse_args(argv)
    try:
        if args.command == 'keys':
            print('keys:', ' '.join(sorted(KEYS)), '| consumer:', ' '.join(sorted(CONSUMER)), '| modifiers:', ' '.join(sorted(MODIFIERS)),
                  '| or any US character, e.g. key ? / key cmd+a')
            return 0
        text = None
        if args.command == 'type':
            if sum(bool(x) for x in (args.text is not None, args.secret, args.stdin)) != 1:
                raise InputError('type takes exactly one of TEXT, --secret, --stdin')
            text = args.text if args.text is not None else getpass.getpass('text (not echoed): ') if args.secret else sys.stdin.read()
            if args.stdin and text.endswith('\n'):
                text = text[:-1]
            lines = text_lines(text) + (press(0, KEYS['return']) if args.enter else [])
        elif args.command == 'key':
            lines = key_lines(args.name) * max(1, args.repeat)
        elif args.command == 'move':
            lines = move_lines(args.dx, args.dy, args.steps)
        elif args.command == 'click':
            lines = click_lines(args.button, args.double)
        elif args.command == 'scroll':
            lines = scroll_lines(args.dy, args.dx)
        elif args.command == 'drag':
            lines = drag_lines(args.dx, args.dy, args.steps)
        elif args.command == 'release':
            lines = ['R']
        elif args.command == 'status':
            lines = ['?']
        else:
            lines = [args.line]
        port = Port(args.device or find_port(), ack=not args.no_ack, delay=args.delay / 1000)
        try:
            if args.command == 'status':
                print(port.send('?'))
                return 0
            if args.command == 'drag':
                port.send(lines[0])
                stats = port.send_paced(lines[1:-1], args.rate)
                port.send(lines[-1])
                print(f"drag: {stats['events_sent']} events sent, span {stats['span_s']:.3f} s, "
                      f"{stats['events_per_s']:.1f} events/s, {stats['late_steps']} late steps, asked {stats['asked_per_s']:g}/s, "
                      f"worst {stats['worst_late_ms']:.1f} ms late, {'real-time' if stats['realtime'] else 'ordinary'} thread")
                for line in warnings(stats):
                    print(f'drag: {line}')
                return 0
            sent = run(port, lines)
        except BaseException:
            # Interrupted or refused half way: nothing stays pressed (the tablet also releases after piano-usb-hid-hold).
            try:
                port.ack = False
                port.send('R')
            except Exception:
                pass
            raise
        finally:
            port.close()
        if text is not None:
            print(f'typed {len(text)} characters ({sent} reports){" + Return" if args.enter else ""}')
        else:
            print(f'{args.command}: {sent} reports')
        return 0
    except InputError as e:
        print(f'piano-input: {e}', file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == '__main__':
    sys.exit(main())
