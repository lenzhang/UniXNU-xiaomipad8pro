#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the Apps-grid animation row while the caller holds the pad lock."""

import argparse
import os
import shlex
import sys
import time
from contextlib import closing
from pathlib import Path

sys.path.insert(0, os.environ.get("PIANO_UI_SCORE_ROOT", str(Path(__file__).resolve().parent)))

from uiscore.display_capture import PAD_PROBE, DisplayCapture, animation_text, fps_text, window_entries
from uiscore.display_rows import action_scores, animation_score, pan_score

OPEN_GRID = f"{PAD_PROBE} clock && /usr/bin/open -b com.apple.apps.launcher"


def capture_animations(capture, hid, cycles):
    filename = "events.jsonl"
    (capture.out / filename).write_text("")
    before = capture.ring()
    events = []
    time.sleep(1)
    for cycle in range(1, cycles + 1):
        opened_at = int(capture.asuser(f"/bin/sh -c {shlex.quote(OPEN_GRID)}").split()[0])
        opened = dict(action="open", cycle=cycle, at_us=opened_at)
        events.append(opened)
        capture.record(filename, opened)
        time.sleep(3)
        escape = dict(action="escape", cycle=cycle, at_us=capture.tablet_us())
        events.append(escape)
        capture.record(filename, escape)
        hid.key("escape")
        time.sleep(2)
    time.sleep(1)
    after = capture.ring()
    start, end = before["now_us"], after["now_us"]
    entries, complete = window_entries(before, after, start, end)
    capture.save("ring-entries.json", entries)
    scored = entries if complete else []
    result = dict(start_us=start, end_us=end, ring_complete=complete, animation=animation_score(scored),
                  window_fps=pan_score(scored, start, end)["fps"] if complete else None)
    result.update(action_scores(scored, events, end))
    capture.save("result.json", result)
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pad")
    parser.add_argument("out")
    parser.add_argument("--hid", help="input port node (defaults to the configured serial)")
    args = parser.parse_args(argv)
    capture = DisplayCapture(args.pad, args.out, args.hid)
    capture.prepare_probe()
    with closing(capture.input()) as hid:
        result = capture_animations(capture, hid, cycles=8)
    actions = ", ".join(f"{action} {animation_text(score)}" for action, score in result["by_action"].items())
    print(f"APPS_ANIM {animation_text(result['animation'])}, {actions}, window {fps_text(result['window_fps'])} fps")


if __name__ == "__main__":
    main()
