#!/usr/bin/env python3
"""Read system bundle bytes and loaded image UUIDs for WindowServer and one Metal client."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

MANIFEST = json.loads(Path(__file__).with_name("manifest.json").read_text())
IMAGES = ("Contents/MacOS/NativeAdrenoMetal", "Contents/MacOS/libvulkan_freedreno.dylib")
UUID = re.compile(r"^\s*0x[0-9a-f]+\s+-\s+0x[0-9a-f]+\s+.*?<([0-9a-f-]{36})>\s+(/.+)$", re.I)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def command(*argv):
    return subprocess.check_output(argv, text=True, timeout=20).strip()


def boot_session():
    return command("/usr/sbin/sysctl", "-n", "kern.bootsessionuuid")


def windowserver():
    pids = command("/usr/bin/pgrep", "-x", "WindowServer").split()
    require(len(pids) == 1, "Expected exactly one WindowServer")
    return int(pids[0])


def process(pid):
    detail = command("/bin/ps", "-p", str(pid), "-o", "lstart=,comm=")
    require(detail, f"Process {pid} is absent")
    return detail


def verify_files(side):
    for name, pin in MANIFEST["files"].items():
        expected = pin["before_sha256" if side == "before" else "sha256"]
        for root in ("bundle", "cryptex_bundle"):
            path = Path(MANIFEST[root]) / name
            if expected is None:
                require(not os.path.lexists(path), f"Unexpected file: {path}")
                continue
            with path.open("rb") as stream:
                actual = hashlib.sha256()
                for block in iter(lambda: stream.read(1024 * 1024), b""):
                    actual.update(block)
            require(actual.hexdigest() == expected, f"Wrong SHA-256: {path}")
            print(f"{expected}  {path}", flush=True)


def mapped_images(sample, side):
    _, marker, images = sample.partition("\nBinary Images:\n")
    require(marker, "sample did not report Binary Images")
    found = []
    for name in IMAGES:
        basename = name.rsplit("/", 1)[1]
        paths = {f"{MANIFEST[key]}/{name}" for key in ("cryptex_bundle", "extensions_bundle")}
        rows = [line for line in images.splitlines() if line.rstrip().endswith("/" + basename)]
        expected = MANIFEST["files"][name]["before_uuid" if side == "before" else "uuid"]
        require(len(rows) == 1, f"Expected one image for {basename}, got {len(rows)}")
        entry = UUID.fullmatch(rows[0].rstrip())
        require(entry and entry[1].upper() == expected and entry[2] in paths,
                f"Wrong UUID or mapping path for {basename}: {rows[0].strip()}")
        found.append(rows[0].strip())
    return found


def verify(side, client, evidence):
    require(client > 0, "Client PID must be positive")
    ws = windowserver()
    require(ws != client, "Supply the PID of a distinct Metal client")
    evidence.mkdir(mode=0o700)
    boot = boot_session()
    identities = {pid: process(pid) for pid in (ws, client)}
    (evidence / "processes.json").write_text(json.dumps(
        {"side": side, "boot": boot, "WindowServer": ws, "client": client, "processes": identities},
        indent=2) + "\n")
    verify_files(side)
    for role, pid in (("WindowServer", ws), ("client", client)):
        report = evidence / f"{role}.sample.txt"
        subprocess.run(["/usr/bin/sample", str(pid), "1", "100", "-file", report], check=True, timeout=20)
        sample = report.read_text(errors="replace")
        require(re.search(rf"^Process:\s+.+\[{pid}\]\s*$", sample, re.M), f"Wrong PID in {report}")
        for row in mapped_images(sample, side):
            print(f"{role} {pid} {row}", flush=True)
    require(boot and boot_session() == boot and windowserver() == ws
            and all(process(pid) == identity for pid, identity in identities.items()),
            "Boot or process identity changed during read-back")
    verify_files(side)
    print(f"VERIFIED {side}: boot={boot} WindowServer={ws} client={client}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("side", choices=("before", "after"))
    parser.add_argument("metal_client_pid", type=int)
    parser.add_argument("new_evidence_directory", type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    try:
        verify(args.side, args.metal_client_pid, args.new_evidence_directory)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f"UNVERIFIED: {error}")
