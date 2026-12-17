#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Attribute PianoA830 `log show` GPU faults to synchronous DirectRenderEngine submits.

Usage:
    brsp-attribute-faults.py --trace /path/to/piano-direct-trace.out \\
        --faults /path/to/faults-launch01.txt [--offset-ms 0.0] [--slack-ms 0.0]

The driver's `submits=1` runtime trace emits one compact local wall-clock line
per synchronous submit (`start=... end=... pass=... pipelines=...`).  Because
both `localtime_r` in the trace and macOS `log show` format timestamps in the
device's local wall clock, timestamps are compared in naive local microseconds
so host timezone differences do not skew attribution.

Supports both `log show --style default` (microsecond precision: `.uuuuuu+ZZZZ`)
and `log show --style compact` (millisecond truncation: `.mmm`, expanded to
`[.mmm000, .mmm999]` unless `--point-match` is given).
"""

from __future__ import annotations

import argparse
from collections import Counter
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import sys
from typing import Iterable, Sequence

TS_RE = re.compile(
    r"^(?P<ymd>\d{4}-\d{2}-\d{2})[T ](?P<hms>\d{2}:\d{2}:\d{2})(?:\.(?P<frac>\d{1,6}))?(?:[+-]\d{2}:?\d{2}|Z)?"
)
FAULT_LINE_RE = re.compile(
    r"^(?P<ts>\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:\.\d{1,6})?(?:[+-]\d{2}:?\d{2}|Z)?)\s+"
    r".*?\bgpu fault\b(?P<body>.*)$"
)
FAR_RE = re.compile(r"\bfar\s+(0x[0-9a-fA-F]+)")
FSR_RE = re.compile(r"\bfsr\s+(0x[0-9a-fA-F]+)")
OWNER_RE = re.compile(r"\bowner=([^\s]+)")
CLIENT_RE = re.compile(r"\buche_client_pf\s+0x[0-9a-fA-F]+\s+\(([^)]+)\)")


@dataclass(frozen=True)
class SubmitRecord:
    submit_id: int
    seq: int
    fence: int
    start_raw: str
    end_raw: str
    start_us: int
    end_us: int
    dur_us: int
    pass_id: int
    chunk: int
    mode: str
    size: str
    draws: int
    pipelines: str
    ablate: str = "none"
    status: str = "ok"
    capture_index: int = 0


@dataclass(frozen=True)
class FaultRecord:
    source: str
    line_no: int
    ts_raw: str
    ts_us: int
    precision_us: int
    far: str
    fsr: str
    owner: str
    client: str


@dataclass(frozen=True)
class Attribution:
    fault: FaultRecord
    adjusted_lo_us: int
    adjusted_hi_us: int
    matches: tuple[SubmitRecord, ...]
    nearest_submit_id: int | None
    nearest_delta_us: int | None


def parse_local_timestamp_us(raw: str) -> tuple[int, int]:
    """Parse YYYY-MM-DD[T ]HH:MM:SS[.frac][±ZZZZ] into (epoch_us, precision_us).

    epoch_us is naive local wall time converted deterministically as UTC seconds
    * 1_000_000 + microseconds, avoiding host-timezone distortion.
    precision_us is the truncation width implied by the fractional digits:
      - 6 digits (`.uuuuuu`): 0 us
      - 3 digits (`.mmm`):    999 us
      - k digits:             10**(6 - k) - 1 us
    """
    m = TS_RE.match(raw.strip())
    if not m:
        raise ValueError(f"unrecognized timestamp: {raw!r}")
    dt = datetime.strptime(f"{m['ymd']} {m['hms']}", "%Y-%m-%d %H:%M:%S").replace(
        tzinfo=timezone.utc
    )
    frac = m["frac"] or ""
    if frac:
        us = int(frac.ljust(6, "0"))
        precision_us = (10 ** (6 - len(frac))) - 1 if len(frac) < 6 else 0
    else:
        us = 0
        precision_us = 999_999
    return int(dt.timestamp()) * 1_000_000 + us, precision_us


def parse_submit_trace(lines: Iterable[str]) -> list[SubmitRecord]:
    records: list[SubmitRecord] = []
    capture_index = 0
    for line in lines:
        line = line.strip()
        if not line:
            continue
        if line.startswith("capture "):
            capture_index += 1
            continue
        if not line.startswith("submit "):
            continue
        fields: dict[str, str] = {}
        for tok in line.split()[1:]:
            if "=" in tok:
                k, v = tok.split("=", 1)
                fields[k] = v
        if "start" not in fields or "end" not in fields or "id" not in fields:
            continue
        start_us, _ = parse_local_timestamp_us(fields["start"])
        end_us, _ = parse_local_timestamp_us(fields["end"])
        if end_us < start_us:
            end_us = start_us
        records.append(
            SubmitRecord(
                submit_id=int(fields["id"]),
                seq=int(fields.get("seq", "0")),
                fence=int(fields.get("fence", "0")),
                start_raw=fields["start"],
                end_raw=fields["end"],
                start_us=start_us,
                end_us=end_us,
                dur_us=int(fields.get("dur_us", str(end_us - start_us))),
                pass_id=int(fields.get("pass", "0")),
                chunk=int(fields.get("chunk", "0")),
                mode=fields.get("mode", "unknown"),
                size=fields.get("size", "0x0"),
                draws=int(fields.get("draws", "0")),
                pipelines=fields.get("pipelines", "none"),
                ablate=fields.get("ablate", "none"),
                status=fields.get("status", "ok"),
                capture_index=capture_index,
            )
        )
    records.sort(key=lambda r: (r.start_us, r.end_us, r.submit_id))
    return records


def parse_fault_lines(
    lines: Iterable[str],
    source: str = "<stdin>",
    *,
    client_filter: str | None = None,
    owner_filter: str | None = None,
) -> list[FaultRecord]:
    faults: list[FaultRecord] = []
    for line_no, raw in enumerate(lines, 1):
        m = FAULT_LINE_RE.match(raw)
        if not m:
            continue
        body = m["body"]
        far_m = FAR_RE.search(body)
        fsr_m = FSR_RE.search(body)
        owner_m = OWNER_RE.search(body)
        client_m = CLIENT_RE.search(body)
        owner = owner_m.group(1) if owner_m else "unknown"
        client = client_m.group(1) if client_m else "unknown"
        if client_filter and client != client_filter:
            continue
        if owner_filter and owner != owner_filter:
            continue
        ts_us, precision_us = parse_local_timestamp_us(m["ts"])
        faults.append(
            FaultRecord(
                source=source,
                line_no=line_no,
                ts_raw=m["ts"],
                ts_us=ts_us,
                precision_us=precision_us,
                far=far_m.group(1) if far_m else "unknown",
                fsr=fsr_m.group(1) if fsr_m else "unknown",
                owner=owner,
                client=client,
            )
        )
    return faults


def attribute_faults(
    submits: Sequence[SubmitRecord],
    faults: Sequence[FaultRecord],
    *,
    offset_ms: float = 0.0,
    slack_ms: float = 0.0,
    point_match: bool = False,
) -> list[Attribution]:
    offset_us = round(offset_ms * 1000.0)
    slack_us = max(0, round(slack_ms * 1000.0))
    results: list[Attribution] = []
    for fault in faults:
        lo = fault.ts_us + offset_us
        hi = lo + (0 if point_match else fault.precision_us)
        matched = tuple(
            s
            for s in submits
            if s.start_us <= hi + slack_us and lo - slack_us <= s.end_us
        )
        nearest_id: int | None = None
        nearest_delta: int | None = None
        if not matched and submits:
            best_abs: int | None = None
            for s in submits:
                # Signed delta from submit interval to fault: negative means fault precedes submit.
                if hi < s.start_us:
                    delta = hi - s.start_us
                elif lo > s.end_us:
                    delta = lo - s.end_us
                else:
                    delta = 0
                if best_abs is None or abs(delta) < best_abs:
                    best_abs = abs(delta)
                    nearest_id = s.submit_id
                    nearest_delta = delta
        results.append(
            Attribution(
                fault=fault,
                adjusted_lo_us=lo,
                adjusted_hi_us=hi,
                matches=matched,
                nearest_submit_id=nearest_id,
                nearest_delta_us=nearest_delta,
            )
        )
    return results


def summarize(attributions: Sequence[Attribution]) -> dict[str, object]:
    exact = [a for a in attributions if len(a.matches) == 1]
    multi = [a for a in attributions if len(a.matches) > 1]
    unmatched = [a for a in attributions if len(a.matches) == 0]
    by_pipeline = Counter(
        f"{a.matches[0].mode} {a.matches[0].size} draws={a.matches[0].draws} {a.matches[0].pipelines}"
        for a in exact
    )
    return {
        "total_faults": len(attributions),
        "exact_one_submit": len(exact),
        "multi_submit": len(multi),
        "unmatched": len(unmatched),
        "exact_pipeline_counts": dict(by_pipeline.most_common()),
    }


def format_pass_entry(s: SubmitRecord) -> str:
    extra = f",ablate={s.ablate}" if s.ablate != "none" else ""
    return (
        f"pass={s.pass_id}(submit={s.submit_id},chunk={s.chunk},seq={s.seq},"
        f"{s.mode},{s.size},draws={s.draws},pipelines={s.pipelines}{extra})"
    )


def format_report(
    attributions: Sequence[Attribution], *, offset_ms: float = 0.0, slack_ms: float = 0.0
) -> str:
    lines: list[str] = []
    for idx, attr in enumerate(attributions, 1):
        f = attr.fault
        if len(attr.matches) == 1:
            status = "EXACT_ONE"
        elif len(attr.matches) > 1:
            status = f"MULTI({len(attr.matches)})"
        else:
            status = "UNMATCHED"
        passes_str = ", ".join(format_pass_entry(s) for s in attr.matches)
        detail = f"passes=[{passes_str}]"
        if not attr.matches and attr.nearest_submit_id is not None and attr.nearest_delta_us is not None:
            detail += f" nearest_submit={attr.nearest_submit_id} delta_ms={attr.nearest_delta_us / 1000.0:+.3f}"
        lines.append(
            f"fault#{idx} ts={f.ts_raw} far={f.far} client={f.client} owner={f.owner} "
            f"match={status} {detail}"
        )
    stats = summarize(attributions)
    lines.append(
        f"SUMMARY: faults={stats['total_faults']} exact_one_submit={stats['exact_one_submit']} "
        f"multi_submit={stats['multi_submit']} unmatched={stats['unmatched']} "
        f"offset_ms={offset_ms:+.3f} slack_ms={slack_ms:.3f}"
    )
    for key, count in stats["exact_pipeline_counts"].items():
        lines.append(f"  exact_one x{count}: {key}")
    return "\n".join(lines)


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--trace", type=Path, required=True, help="DirectRuntimeTrace output file (with submits=1)")
    parser.add_argument("--faults", type=Path, action="append", required=True, help="`log show` fault file(s)")
    parser.add_argument("--offset-ms", type=float, default=0.0, help="Clock offset (ms) added to fault timestamps")
    parser.add_argument("--slack-ms", type=float, default=0.0, help="Match window slack (ms) on each side")
    parser.add_argument("--point-match", action="store_true", help="Do not expand 3-digit compact timestamps to 1 ms")
    parser.add_argument("--client", default=None, help="Optional UCHE client filter (e.g. BR_SP)")
    parser.add_argument("--owner", default=None, help="Optional owner process filter (e.g. WindowServer)")
    parser.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON output")
    args = parser.parse_args(argv)

    submits = parse_submit_trace(args.trace.read_text().splitlines())
    faults: list[FaultRecord] = []
    for path in args.faults:
        faults.extend(
            parse_fault_lines(
                path.read_text().splitlines(),
                source=str(path),
                client_filter=args.client,
                owner_filter=args.owner,
            )
        )
    attributions = attribute_faults(
        submits,
        faults,
        offset_ms=args.offset_ms,
        slack_ms=args.slack_ms,
        point_match=args.point_match,
    )
    if args.as_json:
        payload = {
            "summary": summarize(attributions),
            "faults": [
                {
                    "fault": asdict(a.fault),
                    "matches": [asdict(m) for m in a.matches],
                    "nearest_submit_id": a.nearest_submit_id,
                    "nearest_delta_us": a.nearest_delta_us,
                }
                for a in attributions
            ],
        }
        print(json.dumps(payload, indent=2))
    else:
        print(format_report(attributions, offset_ms=args.offset_ms, slack_ms=args.slack_ms))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
