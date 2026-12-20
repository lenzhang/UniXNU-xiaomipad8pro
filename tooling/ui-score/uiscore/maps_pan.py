# SPDX-License-Identifier: MIT
"""Maps and its matched Finder circle-drag control, run by maps81.py and maps84.py."""

import argparse
import json
import math
import os
import shlex
import subprocess
import time
from contextlib import closing

from .display_capture import DisplayCapture, PAD_PROBE, animation_text, fps_text, window_entries
from .display_rows import action_scores, pan_score, pointer_rate, validate_pan

RATE = 120
RADIUS = 150
FINDER = "com.apple.finder"
MAPS = "com.apple.Maps"


def circle_deltas(seconds, rate=RATE):
    """Start at the top of a 150-point circle and make one turn every two seconds."""
    x, y = 0, 0
    for step in range(1, round(seconds * rate) + 1):
        angle = math.pi * step / rate
        nx = round(RADIUS * math.sin(angle))
        ny = round(RADIUS * (1 - math.cos(angle)))
        yield nx - x, ny - y
        x, y = nx, ny


def measure_drag(capture, hid, label, seconds):
    offset, uncertainty = capture.clock_offset()
    before = capture.ring()
    hid.button(True)
    try:
        # Status is ordered on the same port and does not increment the device command counter.
        # Keep both button transitions and all keyboard reports outside this pointer-only bracket.
        counter_start = time.monotonic()
        status_before = hid.port.send("?")
        drag = hid.drag_paced(circle_deltas(seconds), rate=RATE)
        status_after = hid.port.send("?")
        counter_seconds = time.monotonic() - counter_start
    finally:
        hid.button(False)
    after = capture.ring()
    start = round(drag["first_sent_ns"] / 1000 + offset) if drag["events_sent"] else before["now_us"]
    end = round(drag["last_sent_ns"] / 1000 + offset) if drag["events_sent"] else start
    entries, complete = window_entries(before, after, start, end)
    capture.save(f"{label}-pan-ring-entries.json", entries)
    score = pan_score(entries, start, end)
    if not complete:
        score["fps"] = None
    return dict(score, label=label, start_us=start, end_us=end, ring_complete=complete, clock_error_us=uncertainty,
                hz=after["hz"], drag=drag, steps=drag["events_sent"], steps_per_s=drag["events_per_s"],
                status_before=status_before, status_after=status_after, counter_seconds=counter_seconds,
                pointer_hz=pointer_rate(status_before, status_after, counter_seconds, drag["events_sent"]))


def finder_control(capture, hid, seconds):
    capture.asuser("/usr/bin/open -a Finder /System/Library")
    time.sleep(1.5)
    window = capture.window(FINDER, front=True)
    grabbed = False
    if window:
        pid, x, y, width, _ = window
        for fraction, below_top in ((0.5, 12), (0.62, 12), (0.5, 26), (0.3, 8)):
            tx, ty = x + width * fraction, y + below_top
            px, py = capture.mouse_to(hid, tx, ty)
            if abs(tx - px) >= 8 or abs(ty - py) >= 8:
                continue
            hid.button(True)
            try:
                for _ in range(8):
                    hid.drag_step(5, 0)
            finally:
                hid.button(False)
            moved = capture.window(FINDER, front=True)
            if moved and moved[0] == pid and moved[1:3] != (x, y):
                grabbed = True
                break
    if grabbed:
        result = measure_drag(capture, hid, "finder", seconds)
        # Close the control only while Finder still owns the front window.
        if capture.asuser(f"{PAD_PROBE} front").split()[:1] == [str(pid)]:
            hid.key("cmd+w")
    else:
        result = dict(label="finder", fps=None, pointer_hz=None, reason="Finder title bar did not move")
    result["grabbed"] = grabbed
    capture.save("finder-control.json", result)
    return result


def keyboard_animations(capture, hid, label):
    filename = f"{label}-keyboard-events.jsonl"
    (capture.out / filename).write_text("")
    before = capture.ring()
    events = []
    for action, key in (("zoom", "cmd+equal"), ("zoom", "cmd+minus"), ("arrow-pan", "left"),
                        ("arrow-pan", "up"), ("arrow-pan", "right"), ("arrow-pan", "down")):
        event = dict(action=action, key=key, at_us=capture.tablet_us())
        events.append(event)
        capture.record(filename, event)
        hid.key(key)
        time.sleep(2)
    after = capture.ring()
    entries, complete = window_entries(before, after, before["now_us"], after["now_us"])
    capture.save(f"{label}-keyboard-ring-entries.json", entries)
    result = action_scores(entries if complete else [], events, after["now_us"])
    result["ring_complete"] = complete
    capture.save(f"{label}-keyboard.json", result)
    return result["by_action"]


def sample_maps(capture, label):
    directory = os.environ.get("MAPS_SAMPLE_DIR")
    if directory and label in os.environ.get("MAPS_SAMPLE_LABELS", "z12").split(","):
        path = shlex.quote(f"{directory}/maps-{label}.sample")
        with capture.secret.open("rb") as secret:
            return subprocess.Popen(["timeout", "60", "/tmp/pssh.sh", capture.pad,
                                     f"sudo -S -p '' /usr/bin/sample Maps 5 -file {path}"],
                                    stdin=secret, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return None


def run_maps(capture, hid, seconds):
    finder = finder_control(capture, hid, seconds)
    result = dict(pad=capture.pad, finder=finder, pans=[], keyboard={})
    for zoom in (12, 6):
        label = f"z{zoom}"
        env = os.environ.get("MAPS_OPEN_ENV") if zoom == 12 else None
        args = ["--env", *shlex.split(env)] if env else []
        capture.asuser(shlex.join(["/usr/bin/open", *args, f"maps://?ll=31.23,121.47&z={zoom}"]))
        time.sleep(14 if zoom == 12 else 10)
        window = capture.window(MAPS)
        capture.record("maps81.log", dict(label=label, window=window))
        if not window:
            continue
        result.setdefault("window", window)
        _, x, y, w, h = window
        capture.mouse_to(hid, x + w / 2, y + max(60, h / 2 - RADIUS + 40))
        capture.snapshot(f"maps-{label}")
        sample = sample_maps(capture, label)
        try:
            pan = measure_drag(capture, hid, label, seconds)
        finally:
            if sample:
                sample.wait()
        row = dict(validate_pan(pan, pan["pointer_hz"], finder["fps"]), zoom=zoom)
        result["pans"].append(row)
        capture.save(f"{label}-pan.json", row)
        capture.record("maps81.log", row)
        time.sleep(2)
        capture.snapshot(f"maps-{label}-after-pan")
        result["keyboard"][label] = keyboard_animations(capture, hid, label)
    result["pid"] = (capture.window(MAPS) or [None])[0]
    result["fps"] = [row["fps"] for row in result["pans"]]
    capture.save("result.json", result)
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pad")
    parser.add_argument("out")
    parser.add_argument("seconds", nargs="?", type=float, default=12)
    parser.add_argument("--hid", help="input port node (defaults to the configured serial)")
    args = parser.parse_args(argv)
    capture = DisplayCapture(args.pad, args.out, args.hid)
    capture.prepare_probe()
    with closing(capture.input()) as hid:
        result = run_maps(capture, hid, args.seconds)
    print("MAPS81 " + json.dumps(result), flush=True)
    pan = ", ".join(f"{row['label']} {fps_text(row['fps'])} fps, "
                    f"pointer {fps_text(row['pointer_hz'])}/s, host {fps_text(row['steps_per_s'])}/s"
                    for row in result["pans"]) or "NA"
    print(f"MAPS_PAN Finder {fps_text(result['finder']['fps'])} fps, {pan}")
    for label, keyboard in result["keyboard"].items():
        print(f"MAPS_KEYS {label} zoom {animation_text(keyboard['zoom'])}, "
              f"arrow pan {animation_text(keyboard['arrow-pan'])}")
