#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read a local CPU result or captured multipart body. Print timing fields only."""
import argparse
import csv
from email import policy
from email.parser import BytesParser
import json
import statistics
import sys


def document(raw):
    raw = raw.lstrip()
    if not raw.startswith(b"--"):
        return json.loads(raw)
    boundary = raw.splitlines()[0][2:]
    header = b'Content-Type: multipart/form-data; boundary="' + boundary + b'"\r\n\r\n'
    body = BytesParser(policy=policy.default).parsebytes(header + raw)
    for part in body.iter_parts():
        if part.get_param("name", header="content-disposition") == "document":
            return json.loads(part.get_payload(decode=True))
    raise ValueError("no document in multipart result")


def rows(result):
    for section in result["sections"]:
        for workload in section["workloads"]:
            times = workload.get("runtimes") or []
            warmup = workload.get("runtime_warmup")
            yield (section["name"], workload["name"], workload.get("score"),
                   workload.get("work"), workload.get("threads"), workload.get("runtime"),
                   len(times), statistics.mean(times) if times else None, warmup,
                   warmup + sum(times) if times and warmup is not None else None,
                   workload.get("valid"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("result", type=argparse.FileType("rb"))
    data = document(parser.parse_args().result.read())
    writer = csv.writer(sys.stdout, delimiter="\t", lineterminator="\n")
    writer.writerow(("section", "workload", "score", "work", "threads", "runtime_s",
                     "samples", "mean_s", "warmup_s", "iterations_total_s", "valid"))
    writer.writerows(rows(data))
