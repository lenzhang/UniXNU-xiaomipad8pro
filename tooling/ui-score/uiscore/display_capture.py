# SPDX-License-Identifier: MIT
"""Host transport and artifacts for the attended display runner rows."""

import hashlib
import json
import os
import subprocess
import time
from pathlib import Path

from .pad import Hid, REPO, now_us, unit_serial
from .parsers import parse_ring

PAD_PROBE = "/tmp/ui-score/uiprobe"
RING_COMMAND = "/usr/sbin/sysctl -b machdep.piano_dpu_flip_ring | /usr/bin/base64"


class DisplayCapture:
    def __init__(self, pad, out, hid):
        self.pad, self.out = pad, Path(out)
        self.device = hid or f"/dev/cu.usbmodemPIANO{unit_serial(pad)}5"
        self.private_dir = Path(os.environ.get("PIANO_PRIVATE_DIR", REPO / "private"))
        self.probe = Path(os.environ.get("PIANO_UIPROBE", REPO / "out/ui-score/uiprobe"))
        self.secret = self.private_dir / "login.secret"
        self.out.mkdir(parents=True, exist_ok=True)

    def input(self):
        return Hid(self.device)

    def run(self, command, *, root=False, timeout=90, data=None, check=True):
        if root:
            with self.secret.open("rb") as secret:
                result = subprocess.run(["/tmp/pssh.sh", self.pad, f"sudo -S -p '' {command}"], stdin=secret,
                                        capture_output=True, timeout=timeout, check=check)
        else:
            result = subprocess.run(["/tmp/pssh.sh", self.pad, command], input=data,
                                    stdin=subprocess.DEVNULL if data is None else None,
                                    capture_output=True, timeout=timeout, check=check)
        return result.stdout.decode(errors="replace").strip()

    def asuser(self, command):
        return self.run(f"launchctl asuser 501 sudo -u '#501' {command}", root=True)

    def prepare_probe(self):
        contents = self.probe.read_bytes()
        want = hashlib.sha256(contents).hexdigest()
        if want not in self.run(f"shasum -a 256 {PAD_PROBE}", check=False):
            self.run(f"mkdir -p /tmp/ui-score && cat > {PAD_PROBE}.new && chmod 755 {PAD_PROBE}.new"
                     f" && mv {PAD_PROBE}.new {PAD_PROBE}", data=contents)

    def ring(self):
        return parse_ring(self.run(RING_COMMAND))

    def tablet_us(self):
        return int(self.run(f"{PAD_PROBE} clock").split()[0])

    def clock_offset(self):
        samples = []
        for _ in range(3):
            before = now_us()
            tablet = self.tablet_us()
            after = now_us()
            samples.append(((after - before) / 2, tablet - (before + after) / 2))
        uncertainty, offset = min(samples)
        return offset, uncertainty

    def window(self, bundle, *, front=False):
        windows = []
        for line in self.asuser(f"{PAD_PROBE} wins {bundle}").splitlines():
            fields = line.split()
            if len(fields) >= 6 and fields[5] == "0":
                window = tuple(int(float(v)) for v in fields[:5])
                if window[3] > 0 and window[4] > 0:
                    windows.append(window)
        if front:
            return windows[0] if windows else None
        return max(windows, key=lambda win: win[3] * win[4], default=None)

    def mouse(self):
        return tuple(float(v) for v in self.asuser(f"{PAD_PROBE} mouse").split()[:2])

    def mouse_to(self, hid, x, y):
        for _ in range(10):
            px, py = self.mouse()
            dx, dy = x - px, y - py
            if max(abs(dx), abs(dy)) < 5:
                return px, py
            hid.move(int(dx), int(dy), steps=max(1, int(max(abs(dx), abs(dy)) / 10)))
            time.sleep(0.2)
        return self.mouse()

    def snapshot(self, label):
        result = subprocess.run(["bash", str(self.private_dir / "harness/snap/snap.sh"), self.pad,
                                 label, "--out", str(self.out), "--no-wake"], capture_output=True, timeout=180)
        print(f"snap {label} rc={result.returncode}", flush=True)

    def save(self, filename, data):
        (self.out / filename).write_text(json.dumps(data, indent=2) + "\n")

    def record(self, filename, event):
        with (self.out / filename).open("a") as stream:
            stream.write(json.dumps(event) + "\n")


def window_entries(before, after, start_us, end_us):
    """Use sequence bounds to detect whether the flip ring lost any latches from the measurement."""
    entries = [e for e in after["entries"] if start_us <= e["us"] < end_us]
    complete = (after["total"] >= before["total"] and
                (after["first"] <= before["total"] or
                 bool(after["entries"] and after["entries"][0]["us"] <= start_us)))
    return entries, complete


def fps_text(value):
    return "NA" if value is None else f"{value:.1f}"


def animation_text(score):
    share = score["one_vsync_share"]
    return f"{fps_text(score['fps'])} fps ({share:.1%} 1-vsync)" if share is not None else "NA"
