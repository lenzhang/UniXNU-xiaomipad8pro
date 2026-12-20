# SPDX-License-Identifier: MIT
"""The host's links to one pad: ssh (one control master), root commands (sudo -S, the secret on stdin, never echoed),
the HID input port (piano-input.py's protocol, kept open), and the host-to-pad clock (uiprobe clockd)."""
import importlib.util
import os
import re
import shlex
import subprocess
import time
from pathlib import Path

from . import pace as _pace

REPO = Path(__file__).resolve().parents[3]
PAD_DIR = "/tmp/ui-score"


def now_us():
    return time.monotonic_ns() / 1000.0


def unit_serial(pad):
    key = f"PIANO_{pad.upper()}_SERIAL"
    value = os.environ.get(key, "")
    env = Path.home() / ".config/piano/env"
    if not value and env.is_file():
        for line in env.read_text().splitlines():
            match = re.fullmatch(rf"\s*(?:export\s+)?{key}=[\"']?([^\"'\s#]*)[\"']?\s*(?:#.*)?", line)
            if match:
                value = match[1]
    if not value:
        raise SystemExit(f"{key} is not set (environment or ~/.config/piano/env); or pass --hid")
    return value.upper()


def discover_fe80(iface, key, user="leo", cache=None):
    """The pad's IPv6 link-local on a USB interface (an all-nodes ping; the first address that answers ssh)."""
    cands = []
    if cache and os.path.exists(cache):
        cands.append(open(cache).read().strip())
    mine = subprocess.run(["ifconfig", iface], capture_output=True, text=True).stdout
    own = {l.split()[1].split("%")[0] for l in mine.splitlines() if l.strip().startswith("inet6 fe80")}
    ping = subprocess.run(["ping6", "-c", "2", "-I", iface, "ff02::1"], capture_output=True, text=True).stdout
    for tok in ping.split():
        if tok.startswith("fe80::"):
            a = tok.rstrip(":,").split("%")[0]
            if a not in own and a not in cands:
                cands.append(a)
    for a in cands:
        if not a:
            continue
        r = subprocess.run(["ssh", "-n", "-i", key, "-o", "IdentitiesOnly=yes", "-o", "ConnectTimeout=6", "-o",
                            "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR", "-o",
                            "BatchMode=yes", f"{user}@{a}%{iface}", "true"], capture_output=True)
        if r.returncode == 0:
            if cache:
                open(cache, "w").write(a + "\n")
            return f"{a}%{iface}"
    return None


class Pad:
    def __init__(self, host, key, secret_path, user="leo", log=print):
        self.host, self.key, self.user, self.secret_path, self.log = host, key, user, secret_path, log
        self.ctl = f"/tmp/uiscore-ssh-{os.getpid()}"
        self.base = ["ssh", "-i", key, "-o", "IdentitiesOnly=yes", "-o", "ConnectTimeout=8", "-o", "StrictHostKeyChecking=no",
                     "-o", "UserKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR", "-o", "BatchMode=yes", "-o",
                     "ServerAliveInterval=15", "-o", "ServerAliveCountMax=8", "-o", "ControlMaster=auto", "-o",
                     f"ControlPath={self.ctl}", "-o", "ControlPersist=900", f"{user}@{host}"]

    def run(self, cmd, input=None, timeout=120, check=False, binary=False):
        try:
            r = subprocess.run(self.base + [cmd], input=input, capture_output=True, timeout=timeout, text=not binary)
        except subprocess.TimeoutExpired:
            if check:
                raise
            return subprocess.CompletedProcess(cmd, 124, "" if not binary else b"", "timeout")
        if check and r.returncode != 0:
            raise RuntimeError(f"pad command failed rc={r.returncode}: {cmd[:120]}: {(r.stderr or '')[:300]}")
        return r

    def root(self, cmd, timeout=180, check=False, extra_input=""):
        """cmd as root: sudo -S reads the secret (first stdin line); extra_input follows it."""
        secret = Path(self.secret_path).read_text().splitlines()[0]
        wrapped = f"/usr/bin/sudo -S -p '' /bin/sh -c {shlex.quote(cmd)}"
        r = subprocess.run(self.base + [wrapped], input=secret + "\n" + extra_input, capture_output=True, timeout=timeout,
                           text=True)
        if check and r.returncode != 0:
            raise RuntimeError(f"pad root command failed rc={r.returncode}: {cmd[:120]}: {r.stderr[:300]}")
        return r

    def asuser(self, cmd, timeout=180):
        """cmd (a shell string) in the console user's GUI session, as that user."""
        return self.root(f"{PAD_DIR}/ui-collect.sh asuser /bin/sh -c {shlex.quote(cmd)}", timeout=timeout)

    def push(self, local, remote, mode="644"):
        with open(local, "rb") as f:
            r = subprocess.run(self.base + [f"/bin/cat > {shlex.quote(remote)}.part && /bin/chmod {mode} {shlex.quote(remote)}.part"
                                            f" && /bin/mv {shlex.quote(remote)}.part {shlex.quote(remote)}"],
                               stdin=f, capture_output=True, timeout=1800)
        if r.returncode != 0:
            raise RuntimeError(f"push {local} -> {remote} failed: {r.stderr[:300]}")

    def close(self):
        subprocess.run(["ssh", "-o", f"ControlPath={self.ctl}", "-O", "exit", "x"], capture_output=True)


class Clock:
    """Host monotonic microseconds -> the pad's mach microseconds (the flip ring's clock), from a persistent
    'uiprobe clockd' session; the sample with the smallest round trip wins (error <= its half round trip)."""

    def __init__(self, pad):
        self.pad = pad
        self.offset, self.half_rtt = None, None
        self._start()

    def _start(self):
        self.p = subprocess.Popen(self.pad.base + [f"{PAD_DIR}/uiprobe clockd"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True, bufsize=1)

    def sync(self, n=15):
        """(Re)aligns; a clockd session that died (the pad slept, the link re-enumerated) is started again once."""
        try:
            return self._sync(n)
        except (OSError, RuntimeError, ValueError, IndexError):
            try:
                self.p.kill()
            except Exception:
                pass
            self._start()
            return self._sync(n)

    def _sync(self, n=15):
        samples = []
        for _ in range(n):
            t0 = now_us()
            self.p.stdin.write("x\n")
            self.p.stdin.flush()
            line = self.p.stdout.readline()
            t1 = now_us()
            if not line:
                raise RuntimeError("clockd ended")
            samples.append((t0, int(line.split()[0]), t1))
        best = min(samples, key=lambda s: s[2] - s[0])
        self.offset = best[1] - (best[0] + best[2]) / 2.0
        self.half_rtt = (best[2] - best[0]) / 2.0
        return self.offset, self.half_rtt

    def pad_us(self, host_us):
        return host_us + self.offset

    def close(self):
        try:
            self.p.stdin.write("q\n")
            self.p.stdin.flush()
        except Exception:
            pass
        self.p.terminate()


def _load_input_module():
    spec = importlib.util.spec_from_file_location("piano_input", REPO / "tooling/native/piano-input.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


class Hid:
    """The pad's HID input port, kept open. Individual inputs return the host time halfway between send and ack
    (the event's arrival estimate on the host clock). Paced drag movements return the write statistics."""

    def __init__(self, device, delay_ms=8):
        self.m = _load_input_module()
        self.device = device
        self.port = self.m.Port(device, ack=True, delay=0)
        self.delay = delay_ms / 1000.0
        self.events = []   # (host_us, kind)

    def _send(self, lines, kind, pace=None):
        mid = None
        for line in lines:
            t0 = now_us()
            self.port.send(line)
            t1 = now_us()
            if mid is None:
                mid = (t0 + t1) / 2
            _pace.wait(self.delay if pace is None else pace)
        self.events.append((mid, kind))
        return mid

    def key(self, spec, kind="key"):
        return self._send(self.m.key_lines(spec), kind)

    def type(self, text, gap_s=0.0, kind="type"):
        """Typed text; with gap_s each character is a separate probe event. Returns the characters' event times."""
        out = []
        for ch in text:
            out.append(self._send(self.m.text_lines(ch), kind))
            if gap_s:
                time.sleep(gap_s)
        return out

    def type_secret(self, text):
        for ch in text:
            for line in self.m.text_lines(ch):
                self.port.send(line)
                _pace.wait(self.delay)

    def move(self, dx, dy, steps=1, kind="move"):
        return self._send(self.m.move_lines(dx, dy, steps), kind)

    def button(self, down):
        return self._send([f"P {1 if down else 0:x} 0 0"], "button")

    def drag_step(self, dx, dy, kind="drag"):
        return self._send([f"P 1 {dx} {dy}"], kind, pace=0)

    def drag_paced(self, deltas, rate=120):
        """Send movement reports during a held left button, leaving button transitions to the caller."""
        return self.port.send_paced((f"P 1 {dx} {dy}" for dx, dy in deltas), rate)

    def scroll(self, dy, dx=0, kind="scroll"):
        return self._send(self.m.scroll_lines(dy, dx), kind)

    def click(self, button="left"):
        return self._send(self.m.click_lines(button), "click")

    def consumer(self, name):
        return self._send(self.m.key_lines(name), "consumer")

    def release(self):
        try:
            self.port.send("P 0 0 0")
            self.port.send("K 0")
        except Exception:
            pass

    def close(self):
        self.release()
        try:
            self.port.close()
        except Exception:
            pass
