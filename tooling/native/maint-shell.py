#!/usr/bin/env python3
"""Run shell commands in the Ubuntu release's maintenance RAM image (piano.diag=maintenance: telnetd on its USB NCM
address, port 2323, root shell, no password; xiaomipad-8pro-mainline docs/FLASHING.en.md). Telnet option negotiation is refused.
   maint-shell.py 'COMMAND' [TIMEOUT_SECONDS]      prints the output, exits with the command's status
"""
import base64
import errno
import hashlib
import os
import re
import secrets
import socket
import sys
import time


# The image's fixed USB-link address (see its docs), kept in ~/.config/piano/env as PIANO_MAINT_HOST=...
def env_host():
    if os.environ.get('PIANO_MAINT_HOST'): return os.environ['PIANO_MAINT_HOST']
    path = os.path.expanduser('~/.config/piano/env')
    for line in (open(path) if os.path.isfile(path) else ()):
        if line.startswith('PIANO_MAINT_HOST='): return line.split('=', 1)[1].strip().strip('"')
    sys.exit('PIANO_MAINT_HOST is not set (environment or ~/.config/piano/env)')


def report_error(kind, error, traceback):
    if isinstance(error, OSError) and (isinstance(error, TimeoutError) or error.errno in (
            errno.ECONNRESET, errno.ECONNABORTED, errno.ECONNREFUSED, errno.EPIPE,
            errno.EHOSTUNREACH, errno.ENETDOWN, errno.ENETUNREACH, errno.ETIMEDOUT)):
        print('maintenance connection unavailable', file=sys.stderr)
        sys.exit(125)
    sys.__excepthook__(kind, error, traceback)


def command_lines(cmd, tag):
    """Keep ash's interactive editor out of the script, including its exit/traps."""
    raw = cmd.encode('utf-8')
    if len(raw) <= 400 and not re.search(rb"""['"\x00-\x1f\x7f]""", raw):
        run = f"sh -c '{cmd}'"
        cleanup = ''
    else:
        # Stay below even a 256-byte input line including the redirection.
        # Check the decoded script before sh sees any of it. A lost line must
        # never turn a guarded maintenance operation into a partial script.
        # The maintenance initramfs creates /run but may have no /tmp.
        yield f'umask 077; d=/run; [ -w "$d" ] || d=/tmp; f=$d/ms.{tag}; : > "$f.b64"'
        data = base64.b64encode(raw).decode('ascii')
        for i in range(0, len(data), 224):
            yield f'printf %s {data[i:i + 224]} >> "$f.b64"'
        yield 'base64 -d < "$f.b64" > "$f" && sum=$(sha256sum < "$f") || sum='
        run = f'[ "${{sum%% *}}" = {hashlib.sha256(raw).hexdigest()} ] && sh "$f"'
        cleanup = 'rm -f "$f" "$f.b64"; '

    # Assemble markers at execution time so even a wrapped echo cannot match.
    # One interactive line prevents PS1/PS2 from appearing inside the frame.
    yield (f"printf '\\n__PIANO_BEGIN_%s\\n' {tag}; {run} 2>/dev/null; rc=$?; "
           f"{cleanup}printf '\\n__PIANO_DONE_%s=%d\\n' {tag} \"$rc\"")


def telnet_lines(sock, deadline):
    """Read complete lines, retaining partial IAC sequences across recv calls."""
    iac = None
    line = bytearray()
    while (remaining := deadline - time.monotonic()) > 0:
        sock.settimeout(remaining)
        try:
            data = sock.recv(65536)
        except socket.timeout:
            return
        if not data:
            return
        for byte in data:
            if iac in (251, 252, 253, 254):
                if iac in (251, 253):  # WILL -> DONT, DO -> WONT
                    sock.sendall(bytes([255, 254 if iac == 251 else 252, byte]))
                iac = None
            elif iac == 255:
                if byte == 255:  # escaped literal 0xff
                    line.append(byte)
                iac = byte if byte in (251, 252, 253, 254) else None
            elif byte == 255:
                iac = byte
            elif byte == 10:
                yield bytes(line)
                line.clear()
            else:
                line.append(byte)


def execute(sock, cmd, timeout):
    tag = secrets.token_hex(8)
    ready = f'__PIANO_READY_{tag}'.encode()
    # Disable output translation too, to preserve arbitrary bytes (even CRLF).
    sock.sendall(f"stty -echo -opost && printf '\\n__PIANO_READY_%s\\n' {tag}\n".encode())
    for line in telnet_lines(sock, time.monotonic() + 10):
        if line.rstrip(b'\r') == ready:
            break
    else:
        return 124, b''

    begin = f'__PIANO_BEGIN_{tag}'.encode()
    done = re.compile(rb'__PIANO_DONE_' + tag.encode() + rb'=([0-9]+)\r?')
    lines = telnet_lines(sock, time.monotonic() + timeout)
    sock.sendall(''.join(line + '\n' for line in command_lines(cmd, tag)).encode())
    for line in lines:
        if line in (begin, begin + b'\r'):
            crlf = line.endswith(b'\r')
            break
    else:
        return 124, b''

    body = bytearray()
    for line in lines:
        if match := done.fullmatch(line):
            # The last LF belongs to the footer, even for empty output.
            return int(match[1]), bytes(body[:-1])
        body.extend(line.removesuffix(b'\r') if crlf else line)
        body.append(10)
    return 124, b''


def main():
    sys.excepthook = report_error
    cmd = sys.argv[1]
    timeout = float(sys.argv[2]) if len(sys.argv) > 2 else 120
    with socket.create_connection((env_host(), 2323), timeout=10) as sock:
        status, output = execute(sock, cmd, timeout)
    sys.stdout.buffer.write(output)
    return status


if __name__ == '__main__':
    sys.exit(main())
