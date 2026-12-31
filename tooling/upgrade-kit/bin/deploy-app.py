#!/usr/bin/env python3
"""Generic, zero-hardcoded-hash deployer for signed macOS .app bundles over tablet USB serial.

Stdlib only (Python 3.9+). Auto-detects a single /dev/cu.usbmodemPIANO* port if --serial is omitted.
"""
import argparse
import base64
import fcntl
import glob
import hashlib
import io
import os
import re
import secrets
import select
import shlex
import struct
import subprocess
import sys
import tarfile
import termios
import time
import tty
from pathlib import Path

SERIAL_GLOB = "/dev/cu.usbmodemPIANO*"
B64_CHUNK = 588
MAX_CMD_BYTES = 690


def detect_serial(explicit):
    if explicit:
        return explicit
    matches = sorted(glob.glob(SERIAL_GLOB))
    if len(matches) == 1:
        return matches[0]
    if not matches:
        raise SystemExit(f"ERROR: No USB serial device matched {SERIAL_GLOB}. Pass --serial explicitly.")
    raise SystemExit(f"ERROR: Multiple USB serial devices matched {SERIAL_GLOB}: {matches}. Pass --serial explicitly.")


def drain(fd):
    while select.select([fd], [], [], 0.1)[0]:
        try:
            if not os.read(fd, 65536):
                break
        except BlockingIOError:
            break


def open_serial(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    tty.setraw(fd, termios.TCSANOW)
    attrs = termios.tcgetattr(fd)
    attrs[2] |= termios.CLOCAL | termios.CREAD
    attrs[2] &= ~getattr(termios, "CRTSCTS", 0)
    attrs[4] = attrs[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    try:
        fcntl.ioctl(
            fd,
            getattr(termios, "TIOCMBIS", 0x8004746C),
            struct.pack("I", getattr(termios, "TIOCM_DTR", 2) | getattr(termios, "TIOCM_RTS", 4)),
        )
    except OSError:
        pass
    time.sleep(0.2)
    drain(fd)
    return fd


def run_serial(fd, cmd, timeout=30):
    tok = secrets.token_hex(4)
    beg = f"__BEG_{tok}__"
    end = f"__END_{tok}__"
    line = f"printf '%s%s\\n' '__BEG_' '{tok}__'; {{ {cmd}; }}; rc=$?; printf '%s%s:%d\\n' '__END_' '{tok}__' \"$rc\"\n"
    os.write(fd, line.encode("utf-8"))
    buf = b""
    end_re = re.compile(rf"(?:^|[\r\n]){re.escape(end)}:(\d+)\r?\n?".encode("ascii"))
    deadline = time.time() + timeout
    while time.time() < deadline:
        r, _, _ = select.select([fd], [], [], 0.5)
        if r:
            try:
                chunk = os.read(fd, 65536)
            except BlockingIOError:
                continue
            if chunk:
                buf += chunk
                m = end_re.search(buf)
                if m:
                    rc = int(m.group(1))
                    text = buf[: m.start()].decode("utf-8", "replace")
                    bidx = text.find(beg)
                    if bidx != -1:
                        text = text[bidx + len(beg) :]
                    return text.strip(), rc
    raise RuntimeError(f"Serial command timed out after {timeout}s; tail={buf[-400:]!r}")


def pack_app(app_path):
    if not app_path.is_dir():
        raise SystemExit(f"ERROR: App bundle directory not found: {app_path}")
    if app_path.is_symlink():
        raise SystemExit(f"ERROR: App bundle path must not be a symlink: {app_path}")

    subprocess.run(["codesign", "--verify", "--strict", str(app_path)], check=True)

    data = io.BytesIO()
    files = {}
    with tarfile.open(fileobj=data, mode="w:gz", format=tarfile.USTAR_FORMAT) as tf:
        for node in sorted([app_path, *app_path.rglob("*")]):
            if node.is_symlink():
                raise SystemExit(f"ERROR: Symlink inside app bundle is not allowed: {node}")
            arcname = str(node.relative_to(app_path.parent))
            ent = tf.gettarinfo(str(node), arcname)
            ent.uid = ent.gid = 0
            ent.uname = "root"
            ent.gname = "wheel"
            if node.is_dir():
                ent.mode = 0o755
                tf.addfile(ent)
            else:
                rel = str(node.relative_to(app_path))
                content = node.read_bytes()
                files[rel] = hashlib.sha256(content).hexdigest()
                is_exec = rel.startswith("Contents/MacOS/") and bool(node.stat().st_mode & 0o111)
                ent.mode = 0o755 if is_exec else 0o644
                tf.addfile(ent, io.BytesIO(content))

    archive = data.getvalue()
    archive_sha = hashlib.sha256(archive).hexdigest()
    return archive, archive_sha, files


def parse_args():
    p = argparse.ArgumentParser(description="Deploy a signed .app bundle to the tablet over USB serial.")
    p.add_argument("--app", required=True, help="Local path to .app bundle")
    p.add_argument("--dest", default=None, help="Tablet destination path (default: /Applications/<AppName>)")
    p.add_argument("--backup", default=None, help="Optional backup path for existing --dest (never overwritten)")
    p.add_argument("--serial", default=None, help=f"USB serial path (default: auto-detect single {SERIAL_GLOB})")
    p.add_argument("--expect-bootarg", default=None, help="Require this exact token in kern.bootargs")
    p.add_argument("--smoke-cmd", default=None, help="Optional post-install command to run (prints output & rc)")
    p.add_argument("--dry-run", action="store_true", help="Verify codesign and print hashes only; do not open serial")
    return p.parse_args()


def main():
    args = parse_args()
    app_path = Path(args.app).resolve()
    dest = args.dest or f"/Applications/{app_path.name}"
    backup = args.backup

    archive, archive_sha, files = pack_app(app_path)
    enc = base64.b64encode(archive).decode("ascii")

    print(f"App:     {app_path}")
    print(f"Dest:    {dest}")
    if backup:
        print(f"Backup:  {backup}")
    print(f"Archive: {len(archive)} bytes, sha256={archive_sha}, b64={len(enc)} chars")
    print(f"Files ({len(files)}):")
    for rel, digest in sorted(files.items()):
        print(f"  {digest}  {rel}")
    print("Local codesign --verify --strict: OK")

    if args.dry_run:
        print("Dry run complete (serial port not opened).")
        return 0

    serial_path = detect_serial(args.serial)
    print(f"Serial:  {serial_path}")
    fd = open_serial(serial_path)

    def run(cmd, timeout=30):
        encoded_len = len(cmd.encode("utf-8"))
        if encoded_len > MAX_CMD_BYTES:
            raise RuntimeError(f"Command too long ({encoded_len} > {MAX_CMD_BYTES} bytes): {cmd[:80]}")
        out, rc = run_serial(fd, cmd, timeout)
        if rc != 0:
            raise RuntimeError(f"Remote command failed (rc={rc}): {cmd[:80]}\n{out[-400:]}")
        return out.strip()

    def remote_exists(path):
        q = shlex.quote(path)
        _, rc = run_serial(fd, f"test -e {q} || test -L {q}", 15)
        return rc == 0

    try:
        if args.expect_bootarg:
            bootargs = run("sysctl -n kern.bootargs")
            if args.expect_bootarg not in bootargs.split():
                raise SystemExit(f"ERROR: Bootarg {args.expect_bootarg!r} not found in: {bootargs}")
            print(f"Bootargs OK: contains {args.expect_bootarg}")

        q_dest = shlex.quote(dest)
        dest_exists = remote_exists(dest)
        if dest_exists:
            if not backup:
                raise SystemExit(f"ERROR: {dest} already exists and no --backup path was provided.")
            q_backup = shlex.quote(backup)
            if remote_exists(backup):
                raise SystemExit(f"ERROR: Both {dest} and backup {backup} already exist; refusing to overwrite.")
            run(f"mv -n {q_dest} {q_backup}")
            print(f"Backed up existing {dest} -> {backup}")
            print(run(f"codesign --verify --strict --verbose=2 {q_backup}"))

        run(f"test ! -e {q_dest} && test ! -L {q_dest}")
        tmp_dir = run("mktemp -d /private/tmp/PianoTransfer.XXXXXXXX")
        if not re.fullmatch(r"/private/tmp/PianoTransfer\.[a-zA-Z0-9]{8}", tmp_dir):
            raise RuntimeError(f"Unexpected temp dir path: {tmp_dir!r}")
        q_tmp = shlex.quote(tmp_dir)
        print(f"Staging dir: {tmp_dir}")

        for i in range(0, len(enc), B64_CHUNK):
            chunk = enc[i : i + B64_CHUNK]
            run(f"printf %s '{chunk}' >> {q_tmp}/payload.b64")
        run(f"base64 -D -i {q_tmp}/payload.b64 -o {q_tmp}/payload.tgz")
        got_archive_sha = run(f"shasum -a 256 {q_tmp}/payload.tgz").split()[0]
        if got_archive_sha != archive_sha:
            raise RuntimeError(f"Archive SHA-256 mismatch: got {got_archive_sha}, expected {archive_sha}")
        run(f"tar -xzf {q_tmp}/payload.tgz -C {q_tmp}")

        staged = f"{tmp_dir}/{app_path.name}"
        q_staged = shlex.quote(staged)
        for rel, expected in sorted(files.items()):
            q_file = shlex.quote(f"{staged}/{rel}")
            got = run(f"shasum -a 256 {q_file}").split()[0]
            if got != expected:
                raise RuntimeError(f"Staged file mismatch for {rel}: got {got}, expected {expected}")
        print(run(f"codesign --verify --strict --verbose=2 {q_staged}"))

        run(f"test ! -e {q_dest} && test ! -L {q_dest} && mv -n {q_staged} {q_dest} && test ! -e {q_staged}")
        for rel, expected in sorted(files.items()):
            q_file = shlex.quote(f"{dest}/{rel}")
            got = run(f"shasum -a 256 {q_file}").split()[0]
            if got != expected:
                raise RuntimeError(f"Installed file mismatch for {rel}: got {got}, expected {expected}")
        print(run(f"codesign --verify --strict --verbose=2 {q_dest}"))

        run(f"rm {q_tmp}/payload.b64 {q_tmp}/payload.tgz && rmdir {q_tmp}")
        print("Transfer complete.")

        if args.smoke_cmd:
            out, rc = run_serial(fd, args.smoke_cmd, 30)
            print(f"--- smoke-cmd (exit={rc}) ---")
            print(out.strip())
        return 0
    finally:
        os.close(fd)


if __name__ == "__main__":
    sys.exit(main())
