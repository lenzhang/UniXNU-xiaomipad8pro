#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize PianoTouch SPI clock, loopback, checksum, reload, and pen counters.

Usage:
    pen-spi-log.py LOG_FILE
    pen-spi-log.py -          # read from standard input

Prints counts and timings only: no touch coordinates, Bluetooth addresses, or
device identifiers. Driver statistics are cumulative since boot and normally
print every 60 s after the first 30 s. Read rate is averaged over the whole
minute, so idle intervals and firmware reloads lower it.
"""
import argparse
import re
import sys

STATS_RE = re.compile(
    r"PianoTouch: frames at (\d+) s: (\d+) reads/s.*?checksum ok (\d+), bad (\d+), inconsistent (\d+);.*?"
    r"types \{([^}]*)\}; read (\d+) us avg, (\d+) max"
)
EVENT_PATTERNS = (
    ("SPI", re.compile(r"PianoTouch: geni: SE2 clock.*?-> \d+ Hz")),
    ("loopback", re.compile(r"PianoTouch: geni: loopback \w+")),
    ("pen", re.compile(r"PianoTouch: pen: (?:connected|gone|scan|type-29)[^\n]{0,150}")),
    ("step", re.compile(r"PianoTouch: FAILED at step[^\n]{0,120}")),
)


def summarize(stream):
    """Yield formatted summary lines for a kernel log stream."""
    last = None
    reloads = 0
    seen = set()

    for line in stream:
        if "PianoTouch: start: piano-touch=" in line:
            last = None
            reloads = 0
            seen.clear()
            yield "---- a boot"
        if "recovery: SRAM restoration complete" in line:
            reloads += 1
        for name, pattern in EVENT_PATTERNS:
            match = pattern.search(line)
            if match and (name == "pen" or match.group(0) not in seen):
                seen.add(match.group(0))
                yield f"{name:9}{match.group(0)[12:]}"
        match = STATS_RE.search(line)
        if match:
            at, rate, good, bad, odd = (int(v) for v in match.groups()[:5])
            prev = last if last and last[0] <= at else (0, 0, 0, 0, 0)
            types = dict(item.split(":", 1) for item in match.group(6).split() if ":" in item)
            yield (
                f"{at:6} s  {rate:4} reads/s  ok +{good - prev[1]}  bad +{bad - prev[2]}  "
                f"inconsistent +{odd - prev[3]}  reloads +{reloads - prev[4]}  "
                f"type-29 {types.get('29', '0')}  read {match.group(7)} us avg, {match.group(8)} max"
            )
            last = (at, good, bad, odd, reloads)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Summarize PianoTouch SPI clock, checksum, reload, and Focus Pen packet counters from a kernel log."
    )
    parser.add_argument("log", help="Path to a kernel log file, or '-' to read from stdin.")
    args = parser.parse_args(argv)

    if args.log == "-":
        for out in summarize(sys.stdin):
            print(out)
    else:
        with open(args.log, "r", encoding="utf-8", errors="replace") as fh:
            for out in summarize(fh):
                print(out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
