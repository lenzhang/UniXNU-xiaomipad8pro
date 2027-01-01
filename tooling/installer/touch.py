#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Touch input of the installation environment. This panel's controller hands the kernel raw frames, and the Linux port's piano-thp-live
turns them into an input device; it needs the electrode positions of the panel fitted, which this tablet's own Android has in odm.

Every start of that program resets the controller and loads its firmware (the driver's open). It ends by itself on any error of the stream:
then it is started again, later each time it ends at once. And it stays and reports no finger when the controller has stopped, or is in
its watchdog's state: those show in how often the controller interrupts (Signs), and are answered with a new start, RELOADS times. What
is left after that is said on the page (ui/input_map.h, touch_watch) through STATE, and in this program's log."""
from collections import deque
from pathlib import Path
import json
import os
import re
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from local import LocalSerial  # noqa: E402
from layout import note  # noqa: E402
import stock_firmware  # noqa: E402

LIVE = '/bin/piano-thp-live'
EXTRACT = Path(__file__).with_name('extract-thp-config.py')
CALIBRATION = '/run/piano/thp-calibration.json'
# Electrodes at even distances over the panel's 2136 x 3200 pixels, with the edge numbers of docs/drivers/touch.md: some pixels off where a
# finger is, enough for this installer's buttons and keys.
EVEN = dict(schema=1, rows=40, columns=60, units_per_pixel=10, invert_y=True, calibration=dict(
    row_map=[(2 * i + 1) * 2136 // 80 for i in range(40)], column_map=[(2 * i + 1) * 3200 // 120 for i in range(60)],
    row_maximum=21360, column_maximum=32000, edge_base=2700, edge_size=600, edge_gain=4350))
PROBE_SECONDS = 60   # the storage's, in init: both probe while it runs
FIRMWARE = '/usr/lib/firmware/novatek/piano/novatek_nt36532_piano_fw_{}.bin'   # stage-firmware's
STATE = '/run/piano/touch-state'   # 'ok', or the number on the page's line, and why
NO_CONTROLLER, NO_FIRMWARE, KEEPS_ENDING, QUIET, NO_FINGER = 'T1', 'T2', 'T3', 'T4', 'T5'
PAUSES = (1, 2, 4, 8, 15, 30)   # seconds before the next start of a program that keeps ending, as piano-thp.service
ENDS = 3   # in a row, before the page says so
SETTLED = 60   # a program that has run this long does not keep ending
WORKS = 4   # the page's own measure: TOUCH_SETTLED_MS
RELOADS = 2


def controller(shell):
    """The controller's node in /sys/class/misc, once its driver has bound."""
    for _ in range(PROBE_SECONDS):
        if found := sorted(shell.path('/sys/class/misc').glob('nvt-thp-*')):
            return found[0]
        time.sleep(1)
    raise ValueError('No touch controller')


def configuration(reader, panel):
    """Android's configuration of PANEL ('csot' or 'boe', as the kernel tells them apart)."""
    name = f'piano_nova_{panel}_thp_config.ini'
    found = next(reader.root('odm_a').rglob(name), None)
    if not found:
        raise ValueError(f'Android\'s odm has no {name}')
    return found


def calibrate(shell, node):
    """The fitted panel's electrode positions in CALIBRATION, from Android's configuration; EVEN ones where a later Android has it
    elsewhere or in another form: without touch nobody can type the Wi-Fi password."""
    output = shell.path(CALIBRATION)
    output.unlink(missing_ok=True)
    panel = '-'
    try:
        panel = (node / 'device/panel_vendor').read_text().strip()
        with stock_firmware.stock(shell) as reader:
            subprocess.run([sys.executable, EXTRACT, '--input', configuration(reader, panel), '--output', output], check=True)
        document = json.loads(output.read_text())
    except (ValueError, RuntimeError, OSError, subprocess.SubprocessError) as error:
        note('touch-configuration', panel=panel, taken='even-grid', error=str(error)[:200])
        document = EVEN
    document.setdefault('invert_y', True)
    output.parent.mkdir(parents=True, exist_ok=True)
    staged = output.with_name(output.name + '.tmp')
    staged.unlink(missing_ok=True)
    fd = os.open(staged, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'w') as stream:
        json.dump(document, stream, indent=2)
        stream.write('\n')
    os.replace(staged, output)


class Signs:
    """What the controller's interrupts, counted once a second, say about a program that reports no finger. At rest the controller sends a
    frame every second or two; from the first touch on about 120 a second, a finger on the glass or not; in its watchdog's state its line
    rises 150 times a second, and no frame is valid (docs/drivers/touch.md, §13; measured under macOS)."""
    QUIET_SECONDS = 20
    REST, BUSY, BUSY_SECONDS = 10, 50, 10   # a second
    STUCK, STUCK_SECONDS = 135, 5

    def __init__(self, ignored=(), before=None):
        """BEFORE: the count before this start, whose firmware sends frames by itself once it is loaded."""
        self.ignored, self.before = ignored, before
        self.alive = False
        self.counts = deque(maxlen=self.QUIET_SECONDS + 1)
        self.rested = self.touched = False
        self.last = None   # when there was a finger last

    def rate(self, seconds):
        """Interrupts a second over the last SECONDS, None before there are that many."""
        if len(self.counts) <= seconds:
            return None
        (then, before), (now, count) = self.counts[-1 - seconds], self.counts[-1]
        return (count - before) / max(now - then, 1e-3)

    def look(self, now, count, fingers):
        """What is wrong, or None. FINGERS: whether there were any since the last look."""
        if count is None:
            return None
        self.counts.append((now, count))
        self.alive = self.alive or self.before is not None and count != self.before
        if fingers:
            self.touched, self.last = True, now
        if self.rate(self.QUIET_SECONDS) == 0 and not (self.alive and QUIET in self.ignored):
            return QUIET
        rate = self.rate(self.STUCK_SECONDS)
        if rate is None:
            return None
        if 'stuck' not in self.ignored and rate >= self.STUCK and (self.last is None or now - self.last > self.STUCK_SECONDS):
            return 'stuck'
        self.rested = self.rested or rate < self.REST
        # It was at rest, so something touches the glass now. Without that rest this may be how this controller always is.
        if self.rested and not self.touched and (self.rate(self.BUSY_SECONDS) or 0) >= self.BUSY:
            return NO_FINGER
        return None


def interrupts(shell, node):
    """How often the controller has interrupted; None where the kernel does not say. Its driver names the line after its SPI device."""
    name, found = node.name.removeprefix('nvt-thp-'), None
    try:
        for line in shell.path('/proc/interrupts').read_text().splitlines():
            words = line.split()
            if words and words[-1] == name:
                found = (found or 0) + sum(int(word) for word in words[1:] if word.isdigit())
    except OSError:
        pass
    return found


class Run:
    """One start of piano-thp-live."""
    EVENT = struct.Struct('@llHHi')
    EV_ABS, FINGER = 3, (0x35, 0x36, 0x39)   # ABS_MT_POSITION_X, _Y, ABS_MT_TRACKING_ID

    def __init__(self, shell, node):
        self.shell, self.device, self.input, self.last = shell, None, None, ''
        self.process = subprocess.Popen([LIVE, CALIBRATION, f'/dev/{node.name}'], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True, errors='replace')
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        for line in self.process.stdout:
            self.last = line.strip()
            say(self.shell, self.last)
            if found := re.search(r'\binput=(input\d+)', line):
                self.input = found[1]

    def ended(self):
        return self.process.poll()

    def fingers(self):
        """Whether a finger has come down or moved since the last call."""
        seen = False
        try:
            if self.device is None and self.input:
                event = next(self.shell.path(f'/sys/class/input/{self.input}').glob('event*'), None)
                self.device = event and os.open(self.shell.path(f'/dev/input/{event.name}'), os.O_RDONLY | os.O_NONBLOCK)
            while self.device is not None and (data := os.read(self.device, self.EVENT.size * 256)):
                seen |= any(kind == self.EV_ABS and code in self.FINGER and value >= 0
                            for _, _, kind, code, value in self.EVENT.iter_unpack(data[:len(data) // self.EVENT.size * self.EVENT.size]))
        except OSError:   # nothing more to read, or the device has just gone
            pass
        return seen

    def stop(self):
        """End it; how many frames it has found invalid, None where it does not say."""
        self.process.terminate()
        try:
            self.process.wait(5)
        except subprocess.TimeoutExpired:
            self.process.kill()
        self.close()
        found = re.search(r'\binvalid=(\d+)', self.last)
        return int(found[1]) if found else None

    def close(self):
        self.process.wait()
        self.reader.join(5)
        self.process.stdout.close()
        if self.device is not None:
            os.close(self.device)
            self.device = None


def say(shell, text):
    try:
        up = shell.path('/proc/uptime').read_text().split()[0]
    except (OSError, IndexError):
        up = '-'
    print(f'[{up}] {text}', flush=True)


def state(shell, text):
    """STATE for the page; a line of the log where it is another one."""
    place = shell.path(STATE)
    try:
        if place.is_file() and place.read_text() == text + '\n':
            return
        staged = place.with_name(place.name + '.tmp')
        staged.write_text(text + '\n')
        staged.replace(place)
    except OSError as error:
        text += f' ({error})'
    say(shell, 'state ' + text)


def supervise(shell, node, start=Run, clock=time.monotonic, sleep=time.sleep):
    """Keep one piano-thp-live running on NODE, for ever."""
    try:
        panel = (node / 'device/panel_vendor').read_text().strip()
    except OSError:
        panel = '-'
    ends = reloads = 0
    ignored, quiet = set(), False
    while True:
        signs, began, run, wrong = Signs(ignored, interrupts(shell, node)), clock(), start(shell, node), None
        while wrong is None and run.ended() is None:
            sleep(1)
            fingers = run.fingers()
            if fingers:
                ends = reloads = 0
            wrong = signs.look(clock(), interrupts(shell, node), fingers)
            if wrong and reloads >= RELOADS:
                # As often as it may help. The program stays: a finger may still come, and the page says how to go on without one.
                state(shell, f'{QUIET if wrong == QUIET else NO_FINGER} {wrong} after {reloads} reloads, panel {panel}')
                wrong = None
            elif not wrong and (fingers or clock() - began >= WORKS):
                state(shell, 'ok')
        if wrong == QUIET and signs.alive and quiet and not signs.touched:
            ignored.add(QUIET)   # loaded, it sent frames and went quiet, twice: that is how this controller rests
            say(shell, 'quiet again after the frames of its start: this says nothing here')
        quiet = wrong == QUIET and signs.alive
        if wrong:
            reloads += 1
            say(shell, f'{wrong}: {signs.rate(Signs.STUCK_SECONDS) or 0:.0f} interrupts a second and no finger; loading the controller again')
            invalid = run.stop()
            if wrong == 'stuck' and invalid is not None and invalid < Signs.STUCK * Signs.STUCK_SECONDS / 2:
                ignored.add('stuck')   # valid frames after all: this controller is only faster than those known
                reloads -= 1
                say(shell, 'its frames were valid: this rate says nothing here')
            continue
        code = run.ended()
        run.close()
        ends = 1 if clock() - began >= SETTLED else ends + 1
        say(shell, f'piano-thp-live has ended with {code} after {clock() - began:.0f} s, {ends} in a row')
        if panel != '-' and not shell.path(FIRMWARE.format(panel)).is_file():
            state(shell, f'{NO_FIRMWARE} no firmware for panel {panel} in Android\'s odm')
        elif ends >= ENDS:
            state(shell, f'{KEEPS_ENDING} piano-thp-live keeps ending, panel {panel}')
        sleep(PAUSES[min(ends, len(PAUSES)) - 1])


def main():
    shell = LocalSerial()
    while True:
        try:
            node = controller(shell)
            break
        except ValueError as error:
            state(shell, f'{NO_CONTROLLER} {error}')
    calibrate(shell, node)
    supervise(shell, node)


if __name__ == '__main__':
    main()
