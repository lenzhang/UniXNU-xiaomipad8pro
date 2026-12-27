# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/setup_server.py (the progress of a transaction).
# Changed: a file of its own.
"""How far an installation or update is: the bytes of each step, the download's rate over the last seconds, the time left."""
import time

GIB = 1 << 30
STEPS = {
    'install': ('check', 'partition', 'download', 'assemble', 'boot'),
    'reinstall-macos': ('check', 'partition', 'download', 'assemble', 'boot'),
    'update': ('check', 'download', 'boot'),
    'new-macos': ('check', 'download', 'assemble', 'boot'),   # an update whose macOS is not the installed one
    'update-installer': ('check', 'download'),
    'restore-android': ('check', 'boot', 'partition'),
}
# Nominal sizes and rates until the steps report their own: the progress bar weighs each step by its bytes.
NOMINAL_BYTES = dict(check=64 << 20, partition=1 << 30, download=13 * GIB, assemble=24 * GIB, boot=256 << 20)
UPDATE_DOWNLOAD_BYTES = 2 * GIB
INSTALLER_DOWNLOAD_BYTES = 96 << 20   # installer.img, sealed to boot_a's size
WRITE_RATE = 300e6
DOWNLOAD_RATE = 20e6
# On the tablet the assembly's 24 GiB take 11 minutes.
ASSEMBLE_RATE = 40e6
# A 25 KB/s link (#428) delivers one of transfer.py's 256 KiB reads in about 10 s: a shorter window reads 0 between them.
RATE_WINDOW = 10
# Under 2 s a step's span is mostly its first request's setup (name, TCP, TLS, then again after the redirect).
RATE_MIN_SPAN = 2


def nominal_rate(name):
    return dict(download=DOWNLOAD_RATE, assemble=ASSEMBLE_RATE).get(name, WRITE_RATE)


class Progress:
    """Step states, byte counts and the remaining time of one transaction."""

    def __init__(self, steps, totals):
        self.steps = list(steps)
        self.state = {name: 'pending' for name in self.steps}
        self.done = {name: 0 for name in self.steps}
        self.total = {name: totals.get(name, NOMINAL_BYTES.get(name, 1 << 20)) for name in self.steps}
        self.started = {}
        self.samples = {}
        self.shown = 0

    def activate(self, name):
        if name not in self.state:
            return
        index = self.steps.index(name)
        for earlier in self.steps[:index]:
            if self.state[earlier] != 'done':
                self.state[earlier] = 'done'
                self.done[earlier] = self.total[earlier]
        self.state[name] = 'active'
        if name not in self.started:
            self.started[name] = (time.monotonic(), self.done[name])
            self.samples[name] = [self.started[name]]

    def update(self, name, done, total):
        if name not in self.state:
            return
        if self.state[name] == 'pending':
            self.activate(name)
        if total:
            self.total[name] = total
        self.done[name] = min(done, self.total[name])
        now = time.monotonic()
        samples = self.samples[name]
        samples.append((now, self.done[name]))
        # The first sample kept is the count at the start of any window rate() can still ask for.
        while len(samples) > 1 and samples[1][0] <= now - RATE_WINDOW:
            samples.pop(0)

    def finish(self):
        for name in self.steps:
            self.state[name] = 'done'
            self.done[name] = self.total[name]

    def rate(self, name):
        """Bytes a second of a running step. The download's over the last RATE_WINDOW seconds up to now (or since it
        began), so a stall or a slower network shows at once. The local steps report in a few coarse stages, minutes
        apart: their average since they began, the nominal rate until they first move."""
        if name not in self.started:
            return None
        now = time.monotonic()
        began, at_start = self.started[name]
        elapsed = now - began
        if name != 'download':
            return (self.done[name] - at_start) / elapsed if elapsed > 0 and self.done[name] > at_start else nominal_rate(name)
        if elapsed < RATE_MIN_SPAN:
            return None
        start = max(now - RATE_WINDOW, began)
        base = [done for at, done in self.samples[name] if at <= start][-1]
        return (self.done[name] - base) / (now - start)

    def message(self):
        total = sum(self.total.values())
        # Totals become known as steps report them; what was shown is not taken back.
        self.shown = percent = max(self.shown, int(100 * sum(self.done.values()) / total) if total else 0)
        eta = 0
        steps = []
        for name in self.steps:
            state = self.state[name]
            step = dict(id=name, state=state)
            if state != 'done':
                # The running step at its measured rate, those not started at their nominal ones.
                rate = self.rate(name) if state == 'active' else nominal_rate(name)
                eta = eta + (self.total[name] - self.done[name]) / rate if eta is not None and rate else None
            if name == 'download' and state == 'active':
                step.update(done_bytes=self.done[name], total_bytes=self.total[name],
                            rate_bps=None if rate is None else int(rate))
            steps.append(step)
        return dict(screen='progress', percent=percent, eta_s=None if eta is None else int(eta), steps=steps)
