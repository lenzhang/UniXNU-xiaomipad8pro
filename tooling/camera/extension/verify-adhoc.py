#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Non-destructive verification of the zero-Team-ID ad-hoc PianoCamera extension.

Local mode checks prebuilt/mac (manifest bytes and the exact CDHash XNU's trust cache uses) and, with
--package, the ad-hoc package around it (no Team ID, exact CDHashes).  With --pad it also runs
read-only checks over ssh: sysextd's list and database, the installed extension's ad-hoc signature,
one frame through the extension (PianoCameraCapture --frame), and the running process's CDHash.
Nothing is activated, installed, reset or changed on the tablet; the frame is not written to disk
unless --frame-file names a path there.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import re
import shlex
import subprocess
import sys

SOURCE = Path(__file__).resolve().parent
REPO = SOURCE.parents[2]
EXT = "com.unixnu.PianoCamera.Extension"
HOST = "com.unixnu.PianoCamera"
CAPTURE = HOST + "Capture"
BUNDLE = f"camera/{EXT}.systemextension"
DEPLOYED_APP = "/Applications/PianoCamera.app/Contents/Library/SystemExtensions/" + EXT + ".systemextension"
DEPLOYED_CAPTURE = "/Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture"
RUNTIME = "/usr/local/bin/piano-camera-runtime"
DB_PLIST = "/Library/SystemExtensions/db.plist"
HEX = re.compile(r"[0-9a-f]{40}")


class VerifyError(Exception):
    pass


def package_camera_module():
    spec = importlib.util.spec_from_file_location("package_camera_verify", SOURCE / "package-camera.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def prebuilt_extension_info(prebuilt=REPO / "prebuilt/mac"):
    """The checked-in extension's exact CDHash and executable SHA-256, after checking every manifest member."""
    folder = Path(prebuilt)
    manifest_path = folder / "manifest.json"
    try:
        manifest = json.loads(manifest_path.read_text())
    except (OSError, ValueError) as error:
        raise VerifyError(f"prebuilt manifest: {error}") from None
    members = manifest.get("members") if isinstance(manifest, dict) else None
    if not isinstance(members, dict):
        raise VerifyError("prebuilt manifest: no members")
    prefix = BUNDLE + "/"
    entries = {name[len(prefix):]: entry for name, entry in members.items()
               if isinstance(name, str) and name.startswith(prefix) and isinstance(entry, dict)}
    bundle = folder / BUNDLE
    if bundle.is_symlink() or not bundle.is_dir():
        raise VerifyError(f"no prebuilt {EXT}.systemextension")
    files = {path.relative_to(bundle).as_posix(): path for path in sorted(bundle.rglob("*"))
             if path.is_file() and not path.is_symlink()}
    if not entries or set(files) != set(entries):
        raise VerifyError("prebuilt extension files differ from manifest.json")
    for rel, path in files.items():
        data = path.read_bytes()
        entry = entries[rel]
        if len(data) != entry.get("bytes") or hashlib.sha256(data).hexdigest() != entry.get("sha256"):
            raise VerifyError(f"prebuilt extension {rel}: bytes differ from manifest.json")
    executable = bundle / "Contents/MacOS" / EXT
    data = executable.read_bytes()
    try:
        cdhash = package_camera_module().macho_cdhash(data)
    except SystemExit as error:
        raise VerifyError(f"prebuilt extension: {error}") from None
    return cdhash, hashlib.sha256(data).hexdigest()


def package_info(package, prebuilt=REPO / "prebuilt/mac"):
    """Check the ad-hoc package against prebuilt/mac and return its identifier -> {cdhash, sha256, path}.

    The package's extension must be the exact prebuilt/mac bytes (same SHA-256 and CDHash); every
    manifest entry must carry the exact CDHash of its own Mach-O and no Team ID.
    """
    package = Path(package)
    try:
        record = json.loads((package / "cdhashes.json").read_text())
    except (OSError, ValueError) as error:
        raise VerifyError(f"package manifest: {error}") from None
    rows = record.get("executables") if isinstance(record, dict) else None
    if not isinstance(rows, list) or not all(isinstance(row, dict) for row in rows):
        raise VerifyError("package manifest: no executables")
    entries = {row.get("identifier"): row for row in rows}
    if len(entries) != len(rows) or set(entries) != {EXT, HOST, CAPTURE}:
        raise VerifyError("package manifest: expected the extension, host and capture executables")
    if any(row.get("team") is not None for row in rows):
        raise VerifyError("package manifest: a Team ID is present")
    module = package_camera_module()
    for identifier, row in entries.items():
        path = package / row.get("path", "")
        if not path.is_file():
            raise VerifyError(f"{identifier}: missing {row.get('path')}")
        data = path.read_bytes()
        if hashlib.sha256(data).hexdigest() != row.get("sha256"):
            raise VerifyError(f"{identifier}: bytes differ from the package manifest")
        try:
            cdhash = module.macho_cdhash(data)
        except SystemExit as error:
            raise VerifyError(f"{identifier}: {error}") from None
        if cdhash != row.get("cdhash") or not HEX.fullmatch(cdhash):
            raise VerifyError(f"{identifier}: CDHash differs from the package manifest")
    ext_cdhash, ext_sha = prebuilt_extension_info(prebuilt)
    ext = entries[EXT]
    if ext.get("cdhash") != ext_cdhash or ext.get("sha256") != ext_sha:
        raise VerifyError("package extension differs from prebuilt/mac")
    return entries


def run_remote(ssh, pad, command, timeout):
    argv = shlex.split(ssh) + [pad, command]
    try:
        return subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise VerifyError(f"ssh {pad}: {error}") from None


def check_listing(text):
    for line in text.splitlines():
        if EXT in line and ("activated enabled" in line or "activated_enabled" in line):
            return line.strip()
    raise VerifyError("sysextd list: " + EXT + " is not activated enabled")


def staged_hashes(record):
    values = []
    if "stagedCdhashes" in record:
        plural = record["stagedCdhashes"]
        if isinstance(plural, dict):
            values.extend(plural.keys())
        elif isinstance(plural, list):
            values.extend(plural)
    elif "stagedCdhash" in record:
        values.append(record["stagedCdhash"])
    hashes = set()
    for value in values:
        if isinstance(value, bytes):
            hashes.add(value.hex().lower())
        elif isinstance(value, str):
            clean = value.strip().lower()
            if HEX.fullmatch(clean):
                hashes.add(clean)
    return hashes


def check_db(xml_bytes, expected):
    try:
        db = plistlib.loads(xml_bytes)
    except (ValueError, plistlib.InvalidFileException) as error:
        raise VerifyError(f"db.plist: {error}") from None
    extensions = db.get("extensions") if isinstance(db, dict) else None
    for record in extensions if isinstance(extensions, list) else []:
        if isinstance(record, dict) and record.get("identifier") == EXT:
            if record.get("state") != "activated_enabled":
                raise VerifyError(f"db.plist: state {record.get('state')!r}")
            hashes = staged_hashes(record)
            if expected not in hashes:
                raise VerifyError("db.plist: staged CDHash differs from the prebuilt extension")
            return record
    raise VerifyError(f"db.plist: no {EXT} entry")


def check_codesign(text, expected):
    fields = dict(re.findall(r"^(Identifier|TeamIdentifier|Signature|CDHash|Authority)=(.+)$", text, re.M))
    if fields.get("Identifier") != EXT:
        raise VerifyError("installed extension: wrong identifier")
    if fields.get("CDHash") != expected:
        raise VerifyError("installed extension: CDHash differs from the prebuilt extension")
    if fields.get("Signature") != "adhoc" or fields.get("TeamIdentifier") != "not set":
        raise VerifyError("installed extension: not an ad-hoc signature with no Team ID")
    return fields


def check_frame(text):
    if "FRAME CLIENT PASS" not in text:
        raise VerifyError("frame: capture client did not pass: " + " ".join(text.split())[-200:])
    first = next((line for line in text.splitlines() if line.startswith("first-frame ")), None)
    if first is None or "FourCC=BGRA" not in first:
        raise VerifyError("frame: no first-frame line with FourCC=BGRA")
    end = next((line for line in text.splitlines() if line.startswith("frame end ") and "result=PASS" in line), None)
    if end is None:
        raise VerifyError("frame: frame end did not report PASS")
    return first.strip()


def check_runtime(text, expected):
    if f"runtime CDHash={expected}" not in text:
        raise VerifyError("running extension: CDHash differs")
    if "runtime staged-path=1" not in text:
        raise VerifyError("running extension: not from the staged path")
    if "runtime hash matches registry" not in text:
        raise VerifyError("running extension: hash registry check failed")
    return "runtime CDHash=" + expected


def live_verify(ssh, pad, expected, timeout, frame_file=None):
    listing = run_remote(ssh, pad, "/usr/bin/systemextensionsctl list", timeout)
    if listing.returncode:
        raise VerifyError("sysextd list: " + " ".join((listing.stdout + listing.stderr).split())[-200:])
    print("PASS sysextd:", check_listing(listing.stdout + listing.stderr))

    db = run_remote(ssh, pad, f"/usr/bin/plutil -convert xml1 -o - {DB_PLIST}", timeout)
    if db.returncode:
        raise VerifyError("db.plist: " + " ".join((db.stdout + db.stderr).split())[-200:])
    check_db(db.stdout.encode(), expected)
    print("PASS db.plist: activated_enabled with CDHash", expected)

    signed = run_remote(ssh, pad, f"/usr/bin/codesign -dvvv --arch arm64 {DEPLOYED_APP}", timeout)
    if signed.returncode:
        raise VerifyError("installed extension: " + " ".join((signed.stdout + signed.stderr).split())[-200:])
    check_codesign(signed.stdout + signed.stderr, expected)
    print("PASS installed extension: ad-hoc, TeamIdentifier=not set, CDHash", expected)

    command = DEPLOYED_CAPTURE + " --frame"
    if frame_file:
        command += " " + shlex.quote(frame_file)
    frame = run_remote(ssh, pad, command, max(timeout, 120))
    if frame.returncode:
        raise VerifyError("frame: " + " ".join((frame.stdout + frame.stderr).split())[-200:])
    print("PASS frame:", check_frame(frame.stdout + frame.stderr))

    runtime = run_remote(
        ssh, pad,
        f"p=$(pgrep -f '{EXT}' | head -1); echo \"pid=$p\"; test -n \"$p\" || exit 3; "
        f"{RUNTIME} \"$p\" {expected}", timeout)
    if runtime.returncode:
        raise VerifyError("running extension: " + " ".join((runtime.stdout + runtime.stderr).split())[-200:])
    print("PASS runtime:", check_runtime(runtime.stdout + runtime.stderr, expected))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--prebuilt", type=Path, default=REPO / "prebuilt/mac", help="prebuilt/mac folder")
    parser.add_argument("--package", type=Path, metavar="DIR", help="ad-hoc package to check against prebuilt/mac")
    parser.add_argument("--pad", metavar="NAME", help="run the read-only live checks on this tablet over ssh")
    parser.add_argument("--ssh", default="/tmp/pssh.sh", help="ssh wrapper command (default /tmp/pssh.sh)")
    parser.add_argument("--timeout", type=int, default=120, help="seconds per ssh command")
    parser.add_argument("--frame-file", metavar="REMOTE_PATH", help="also save the first frame to this path on the tablet")
    args = parser.parse_args(argv)
    try:
        expected, ext_sha = prebuilt_extension_info(args.prebuilt)
        print(f"CDHASH {EXT} {expected}")
        if args.package:
            entries = package_info(args.package, args.prebuilt)
            for identifier in (HOST, CAPTURE):
                print(f"CDHASH {identifier} {entries[identifier]['cdhash']}")
            print("PACKAGE ad-hoc: extension bytes match prebuilt/mac")
        if args.pad:
            live_verify(args.ssh, args.pad, expected, args.timeout, args.frame_file)
        return 0
    except VerifyError as error:
        print(f"verify-adhoc: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
