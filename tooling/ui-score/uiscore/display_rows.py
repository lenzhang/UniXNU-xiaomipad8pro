# SPDX-License-Identifier: MIT
"""Scoring for Apps-grid and Maps runner rows. Times are in tablet-clock microseconds."""

from collections import Counter
import re
from statistics import median

BURST_SPLIT_US = 50_000
MIN_BURST_US = 300_000
MIN_POINTER_HZ = 110
MIN_FINDER_FPS = 100


def _vsync_histogram(entries):
    return Counter((b["frame_before"] - a["frame_before"]) & 0xffffffff
                   for a, b in zip(entries, entries[1:]))


def _bursts(entries):
    start = 0
    for index, (a, b) in enumerate(zip(entries, entries[1:]), 1):
        if b["us"] - a["us"] >= BURST_SPLIT_US:
            yield entries[start:index]
            start = index
    if entries:
        yield entries[start:]


def _summarize_bursts(bursts):
    rows = []
    histogram = Counter()
    for burst in bursts:
        start, end = burst[0]["us"], burst[-1]["us"]
        span = end - start
        if span >= MIN_BURST_US:
            hist = _vsync_histogram(burst)
            histogram.update(hist)
            rows.append(dict(start_us=start, end_us=end, latches=len(burst),
                             fps=(len(burst) - 1) * 1e6 / span, gap_histogram_vsync=dict(sorted(hist.items()))))
    span = sum(row["end_us"] - row["start_us"] for row in rows)
    gaps = sum(histogram.values())
    return dict(fps=gaps * 1e6 / span if span else None, one_vsync_share=histogram[1] / gaps if gaps else None,
                seconds=span / 1e6, gap_histogram_vsync=dict(sorted(histogram.items())), bursts=rows)


def animation_score(entries):
    """Pool adjacent latch intervals across bursts. The first latch of each burst anchors the clock."""
    return _summarize_bursts(_bursts(sorted(entries, key=lambda e: e["us"])))


def action_scores(entries, events, end_us):
    """Score each action until the next timestamp and pool its bursts with others of the same action."""
    ordered = sorted(entries, key=lambda e: e["us"])
    markers = sorted(events, key=lambda e: e["at_us"])
    per_event = []
    by_action = {}
    for index, event in enumerate(markers):
        stop = markers[index + 1]["at_us"] if index + 1 < len(markers) else end_us
        bursts = list(_bursts([e for e in ordered if event["at_us"] <= e["us"] < stop]))
        per_event.append({**event, "end_us": stop, **_summarize_bursts(bursts)})
        by_action.setdefault(event["action"], []).extend(bursts)
    return dict(events=per_event, by_action={key: _summarize_bursts(bursts) for key, bursts in by_action.items()})


def pan_score(entries, start_us, end_us):
    """Continuous pan-window latch rate, with every observed integer-vsync gap retained."""
    span = (end_us - start_us) / 1e6
    ordered = sorted((e for e in entries if start_us <= e["us"] < end_us), key=lambda e: e["us"])
    gaps_ms = [(b["us"] - a["us"]) / 1000 for a, b in zip(ordered, ordered[1:])]
    return dict(seconds=span, latches=len(ordered), fps=len(ordered) / span if span > 0 else None,
                gap_histogram_vsync=dict(sorted(_vsync_histogram(ordered).items())),
                gap_med_ms=median(gaps_ms) if gaps_ms else None, gap_max_ms=max(gaps_ms, default=None),
                gaps_over_50ms=sum(gap > 50 for gap in gaps_ms))


def pointer_rate(before, after, seconds, events_sent):
    """Measure the device command delta around an exclusive stream containing only pointer reports."""
    initial = re.search(r"\bcommands\s+(\d+)\b", before)
    final = re.search(r"\bcommands\s+(\d+)\b", after)
    delta = (int(final[1]) - int(initial[1])) & 0xffffffff if initial and final else None
    # A larger delta cannot be attributed to this stream (e.g. another input writer or a counter reset).
    return delta / seconds if delta is not None and delta <= events_sent and seconds > 0 else None


def validate_pan(pan, pointer_hz, finder_fps):
    """Keep the measured rate in the artifact and publish a Maps score only with a valid stimulus."""
    reasons = []
    if pan["fps"] is None:
        reasons.append("pan latch rate unavailable")
    if pointer_hz is None or pointer_hz < MIN_POINTER_HZ:
        reasons.append("tablet pointer rate below 110/s or unavailable")
    if finder_fps is None or finder_fps < MIN_FINDER_FPS:
        reasons.append("Finder control below 100 fps or unavailable")
    return dict(pan, fps=pan["fps"] if not reasons else None, measured_fps=pan["fps"], valid=not reasons,
                invalid_reasons=reasons, pointer_hz=pointer_hz, finder_fps=finder_fps)
