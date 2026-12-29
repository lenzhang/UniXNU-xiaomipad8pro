#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Parse the Direct statistics dump (docs/drivers/gpu-userspace.md, "Direct statistics on demand").

The dump is one line per group, ``direct_stats v=1 pid=P proc=NAME group=G key=value ...``. A value
is an integer, a decimal, a token, or a comma list of integers (``p50,p90,p99,max`` for an interval,
``calls,bytes,us,max_us`` for a copy cause). Lines may carry a ``log show`` prefix; anything before
``direct_stats`` is dropped and lines without it are ignored, so the 10 s cadence's own lines that
the dump repeats do not disturb it.

    log show --last 5m --style compact \\
        --predicate 'subsystem == "com.unixnu.piano.direct" AND category == "stats"' | direct_stats.py
"""

import argparse
import json
import re
import sys

VERSION = 1
GROUPS = ("header", "queue", "schedule", "cpu_copy", "texture_transfer", "pipeline", "submit", "reach", "end")
_FIELD = re.compile(r"([A-Za-z0-9_]+)=(\S*)")
_NUMBER = re.compile(r"-?\d+(\.\d+)?")


def value(text):
    """An int, a float, a list of ints for a comma list, or the token itself."""
    if "," in text:
        parts = text.split(",")
        if all(_NUMBER.fullmatch(part) for part in parts):
            return [int(part) if "." not in part else float(part) for part in parts]
        return text
    if _NUMBER.fullmatch(text):
        return int(text) if "." not in text else float(text)
    return text


def parse_line(line):
    """The fields of one dump line as a dict, or None for any other line."""
    start = line.find("direct_stats ")
    if start < 0:
        return None
    words = line[start + len("direct_stats "):].split()
    fields = {}
    for word in words:
        match = _FIELD.fullmatch(word)
        if not match:
            raise ValueError(f"not key=value: {word!r} in {line.strip()!r}")
        key, raw = match.groups()
        if key in fields:
            raise ValueError(f"duplicate key {key!r} in {line.strip()!r}")
        fields[key] = value(raw)
    for key in ("v", "pid", "proc", "group"):
        if key not in fields:
            raise ValueError(f"missing {key!r} in {line.strip()!r}")
    if fields["v"] != VERSION:
        raise ValueError(f"unknown dump version {fields['v']!r}")
    if fields["group"] not in GROUPS:
        raise ValueError(f"unknown group {fields['group']!r}")
    return fields


def parse(lines):
    """Dumps in order: {"pid", "proc", "dump", "complete", "groups": {group: fields}, "queues": [fields]}.

    A header line opens a process's dump and its end line closes it; lines of several processes
    may interleave, as `log show` merges them by time."""
    dumps, open_dumps = [], {}
    for line in lines:
        fields = parse_line(line)
        if fields is None:
            continue
        pid, group = fields["pid"], fields["group"]
        if group == "header":
            current = {"pid": pid, "proc": fields["proc"], "dump": fields.get("dump"), "complete": False,
                       "groups": {}, "queues": []}
            dumps.append(current)
            open_dumps[pid] = current
            current["groups"]["header"] = fields
            continue
        current = open_dumps.get(pid)
        if current is None:
            # A dump read by `format` without the os_log end line, or a log window that cut the header.
            current = {"pid": pid, "proc": fields["proc"], "dump": None, "complete": False, "groups": {}, "queues": []}
            dumps.append(current)
            open_dumps[pid] = current
        if group == "queue":
            current["queues"].append(fields)
        elif group == "end":
            current["complete"] = True
            current["groups"]["end"] = fields
            del open_dumps[pid]
        else:
            if group in current["groups"]:
                raise ValueError(f"group {group!r} twice in the dump of pid {pid}")
            current["groups"][group] = fields
    return dumps


def summary(dump):
    """A few lines a person reads first: per queue the frame total and GPU interval, the schedule order,
    the copy causes that cost time and the pipeline totals."""
    out = [f"pid {dump['pid']} {dump['proc']} dump {dump['dump']}"]
    for queue in dump["queues"]:
        total = queue.get("total_us", [0, 0, 0, 0])
        gpu = queue.get("gpu_us", [0, 0, 0, 0])
        out.append(f"  queue {queue['queue']}: records {queue['records']} dropped {queue['dropped']}"
                   f" total_us p50 {total[0]} p99 {total[2]} gpu_us p50 {gpu[0]} p99 {gpu[2]}"
                   f" late_scheduled {queue['scheduled_after_gpu_done']}")
    schedule = dump["groups"].get("schedule")
    if schedule:
        out.append(f"  schedule before {schedule['before_gpu_done']} after {schedule['after_gpu_done']}"
                   f" unknown {schedule['unknown']}")
    copies = dump["groups"].get("cpu_copy", {})
    causes = sorted(((key, v) for key, v in copies.items() if isinstance(v, list)), key=lambda item: -item[1][2])
    for key, (calls, size, micros, longest) in causes:
        if calls:
            out.append(f"  cpu_copy {key}: {calls} calls {size} bytes {micros} us (max {longest} us)")
    pipeline = dump["groups"].get("pipeline")
    if pipeline:
        render = pipeline["render_create_us"]
        out.append(f"  pipeline render {pipeline['render_created']} ({render[0]} us, max {render[1]})"
                   f" compute {pipeline['compute_created']} key_material_peak_bytes {pipeline['key_material_peak_bytes']}")
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("input", nargs="?", help="a saved dump or log; stdin when omitted")
    parser.add_argument("--json", action="store_true", help="print the parsed dumps as JSON")
    args = parser.parse_args(argv)
    if args.input:
        with open(args.input, encoding="utf-8", errors="replace") as handle:
            dumps = parse(handle)
    else:
        dumps = parse(sys.stdin)
    if args.json:
        json.dump(dumps, sys.stdout, indent=1)
        print()
    else:
        for dump in dumps:
            print("\n".join(summary(dump)))
    return 0 if dumps else 1


if __name__ == "__main__":
    sys.exit(main())
