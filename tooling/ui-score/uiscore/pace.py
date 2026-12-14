# SPDX-License-Identifier: MIT
"""Host-side pacing that does not depend on OS short-sleep timer slack.

On the USB host, processes under UTILITY QoS see time.sleep(0.008) return after 40-50 ms (p50)
under load due to timer coalescing, starving injected HID drags. wait() sleeps only while more than
SLEEP_GUARD_S remains and busy-waits on a monotonic clock for the final window.
"""
import math
import time

SLEEP_GUARD_S = 0.12


def wait(seconds, *, clock=time.monotonic, sleep=time.sleep):
    """Block until clock() >= start + seconds; busy-wait the final SLEEP_GUARD_S."""
    if seconds <= 0:
        return
    now = clock()
    deadline = now + seconds
    while True:
        rem = deadline - now
        if rem <= SLEEP_GUARD_S + 1e-9:
            break
        sleep(rem - SLEEP_GUARD_S)
        now = clock()
    while now < deadline:
        now = clock()


def _percentile(sorted_vals, p):
    if not sorted_vals:
        return None
    k = max(1, int(math.ceil(p / 100.0 * len(sorted_vals))))
    return sorted_vals[min(k, len(sorted_vals)) - 1]


def probe_timer_slack(n=20, gap=0.008):
    """Measure n real time.sleep(gap) calls on this host -> summary dict (ms, rounded to 0.1)."""
    samples = []
    for _ in range(n):
        t0 = time.monotonic()
        time.sleep(gap)
        samples.append((time.monotonic() - t0) * 1000.0)
    samples.sort()
    return {
        "n": len(samples),
        "gap_ms": round(gap * 1000.0, 1),
        "p50_ms": round(_percentile(samples, 50), 1) if samples else None,
        "p90_ms": round(_percentile(samples, 90), 1) if samples else None,
        "max_ms": round(samples[-1], 1) if samples else None,
    }
