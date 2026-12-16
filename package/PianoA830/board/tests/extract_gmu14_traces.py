#!/usr/bin/env python3
"""Extract the five named captures as numeric frames for test_gpu_gmu14_replay."""
import re
import sys
from pathlib import Path

TRACES = {
    "S43-GB1": "s43-gate-pad1-20261216-0646/qual607-log-0751.txt",
    "S43-GB2": "s43-gate-pad1-20261216-0646/gb2/qual607-log-postgb2.txt",
    "S44-GB1": "s44-gate-pad1-20261216-1238/qual607-log-gb1.txt",
    "S44-GB2": "s44-gate-pad1-20261216-1238/qual607-log-gb2.txt",
    "S46-GB1": "s46-gate-pad2-20261216-1603/qual607-log-gb1.txt",
}
ROW = re.compile(r"\b(R3b THERM|R3b LV|R3a TEMP) at-us=(\d+) (.*)")
FIELDS = re.compile(r"([\w-]+)=([^ ]+)")


def extract(source, destination):
    records = {name: {} for name in ("R3b THERM", "R3b LV", "R3a TEMP")}
    with source.open() as log:
        for line in log:
            match = ROW.search(line)
            if match:
                kind, timestamp, fields = match.groups()
                records[kind][int(timestamp)] = dict(FIELDS.findall(fields))

    with destination.open("w") as out:
        previous = None
        for timestamp, therm in sorted(records["R3b THERM"].items()):
            level = records["R3b LV"][timestamp]
            board = records["R3a TEMP"][timestamp]
            assert therm["raw"] == level["raw"] and therm["filtered"] == level["filt"]
            seq, reads = int(therm["seq"]), int(therm["reads"])
            assert previous is None or seq - previous == reads
            previous = seq
            peak = max(map(int, therm["peaks"].split(",")))
            assert therm["board-cap"] == "0" and therm["healthy"] == "1"
            assert board["gpu-valid"] == "ff" and therm["min-valid"] == "ff"
            assert board["board-ok"] == "1" and board["state"] == "2"
            assert board["valid"] == "3" and board["disabled"] == "0"
            assert int(level["tab"]) == 3 and level["mode"] == "0"
            samples = board["sample-us"].split(",")
            print(timestamp, seq, therm["raw"], therm["filtered"], peak,
                  level["lvl"], level["cap"] if level["bind"] == "thermal" else 14,
                  level["skin"], level["skin-ok"], level["xo"],
                  board["rounds"], board["period"], board["msm"], board["quiet"],
                  *samples, file=out)


if __name__ == "__main__":
    source, out = map(Path, sys.argv[1:])
    out.mkdir(parents=True, exist_ok=True)
    for label, path in TRACES.items():
        extract(source / path, out / f"{label}.txt")
