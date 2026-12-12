#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Local ash/PTY transport regressions. No host configuration, network or device."""
import base64
import importlib.util
import os
from pathlib import Path
import pty
import shlex
import socket
import subprocess
import tempfile
import termios
import unittest

spec = importlib.util.spec_from_file_location('maint_shell', Path(__file__).with_name('maint-shell.py'))
ms = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ms)


class FakePTY:
    """Run the actual lines in sh, with a PTY for stty and a noisy interactive editor."""

    def __init__(self, case):
        self.master, self.slave = pty.openpty()
        case.addCleanup(os.close, self.master)
        case.addCleanup(os.close, self.slave)
        tmp = tempfile.TemporaryDirectory()
        case.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / "run").mkdir()
        (self.root / "tmp").mkdir()
        self.buffer = bytearray(b'\xff\xfb\x01\xff\xfd\x03welcome\r\npiano-maint# ')
        self.options = []
        self.lines = []
        self.wraps = 0
        self.truncated = False
        self.drop_chunk = self.crlf = self.no_ready = self.no_footer = False

    def settimeout(self, timeout):
        self.timeout = timeout

    def recv(self, size):
        if not self.buffer:
            raise socket.timeout
        # Even the status digits, option triplets and escaped FF can be split.
        n = min(size, 1 if len(self.buffer) < 90 or self.buffer.startswith(b'\xff') else 37)
        data = bytes(self.buffer[:n])
        del self.buffer[:n]
        return data

    def sendall(self, data):
        if data.startswith(b'\xff'):
            self.options.append(data)
            return
        handshake = not self.lines
        if not handshake and termios.tcgetattr(self.slave)[3] & termios.ECHO:
            raise AssertionError('sent a command before disabling echo')
        script = []
        for line in data.splitlines():
            self.lines.append(line)
            if len(line) >= 1024:
                self.truncated = True
                line = line[:1023]
            if self.drop_chunk and line.startswith(b'printf %s '):
                self.drop_chunk = False
                continue
            # Simulate ash redrawing even with the terminal driver's ECHO off.
            wrapped = [line[i:i + 80] for i in range(0, len(line), 80)]
            self.wraps += len(wrapped) - 1
            self.buffer.extend(b'piano-maint# ' + b'\r\n'.join(wrapped) + b'\r\n')
            script.append(line.replace(b'd=/run', b'd=./run').replace(b'd=/tmp', b'd=./tmp'))
        if handshake and self.no_ready:
            return
        output = subprocess.check_output(
            ['sh', '-c', b"\nprintf 'piano-maint# '\n".join(script)], cwd=self.root,
            stdin=self.slave, stderr=subprocess.STDOUT, timeout=5)
        if self.no_footer and not handshake:
            output = output.split(b'__PIANO_DONE_')[0]
        if self.crlf:
            output = output.replace(b'\n', b'\r\n')
        self.buffer.extend(output.replace(b'\xff', b'\xff\xff') + b'piano-maint# ')


class TestMaintenanceShell(unittest.TestCase):
    def setUp(self):
        self.pty = FakePTY(self)

    def run_command(self, cmd):
        result = ms.execute(self.pty, cmd, 5)
        self.assertFalse(self.pty.truncated)
        self.assertTrue(self.pty.lines[0].startswith(b'stty -echo'))
        self.assertLess(len(self.pty.lines[0]), 80)
        self.assertEqual(list(self.pty.root.rglob('ms.*')), [])
        return result

    def test_wrapped_echo_and_prompts_do_not_reach_strict_base64(self):
        raw = bytes(range(256)) * 16
        (self.pty.root / 'sample').write_bytes(raw)
        self.pty.crlf = True
        rc, output = self.run_command('dd if=sample bs=4096 skip=0 count=1 2>/dev/null | base64')
        self.assertEqual(rc, 0)
        self.assertGreater(self.pty.wraps, 0)
        self.assertEqual(base64.b64decode(b''.join(output.split()), validate=True), raw)
        self.assertEqual(len(self.pty.lines), 2)
        self.assertEqual(self.pty.options, [b'\xff\xfe\x01', b'\xff\xfc\x03'])

    def test_binary_exact_including_crlf_nul_and_iac(self):
        raw = bytes(range(256)) + b'\r\n\xff\xfb\x01\r'
        (self.pty.root / 'sample').write_bytes(raw)
        self.assertEqual(self.run_command('cat sample'), (0, raw))

    def test_prompt_and_foreign_markers_in_payload_are_preserved(self):
        data = b'piano-maint# \n__PIANO_DONE_other=0\n__PIANO_BEGIN_other\n\n'
        (self.pty.root / 'sample').write_bytes(data)
        self.assertEqual(self.run_command('cat sample; exit 137'), (137, data))

    def test_empty_stdout(self):
        self.assertEqual(self.run_command('echo diagnostic >&2; exit 7'), (7, b''))

    def test_no_trailing_newline(self):
        self.assertEqual(self.run_command('printf result'), (0, b'result'))

    def test_long_nested_script_below_ash_limit(self):
        value = "a'bc" * 900
        script = 'set -e; printf %s ' + shlex.quote(value) + '; exit 23'
        cmd = 'sh -c ' + shlex.quote(script)
        self.assertGreater(len(cmd), 3000)
        self.assertEqual(self.run_command(cmd), (23, value.encode()))
        self.assertLessEqual(max(map(len, self.pty.lines)) + 1, 256)
        self.assertGreater(sum(b'>>' in line for line in self.pty.lines), 10)
        self.assertLess(self.pty.lines[-1].index(b'rm -f'), self.pty.lines[-1].index(b'__PIANO_DONE_'))

    def test_utf8_threshold_and_short_quotes(self):
        for cmd, upload in [('x=' + 'é' * 199, False), ('x=' + 'é' * 200, True),
                            ("echo 'a'", True), ('echo "a"', True), ('true\ntrue', True)]:
            with self.subTest(cmd=cmd):
                lines = list(ms.command_lines(cmd, 'test'))
                self.assertEqual(len(lines) > 1, upload)
                self.assertTrue(all('\n' not in line for line in lines))

    def test_multiline_and_quotes(self):
        self.assertEqual(self.run_command("x='one two'\nprintf '%s\\n' \"$x\"\nexit 39"), (39, b'one two\n'))

    def test_missing_run_uses_tmp(self):
        (self.pty.root / 'run').rmdir()
        self.assertEqual(self.run_command('printf "%s" "$0"'), (0, self.script_path('tmp')))

    def script_path(self, directory):
        tag = self.pty.lines[0].split()[-1]
        return b'./' + directory.encode() + b'/ms.' + tag

    def test_no_tmp_on_stock_ramdisk(self):
        (self.pty.root / 'tmp').rmdir()
        self.assertEqual(self.run_command('printf "%s" "$0"'), (0, self.script_path('run')))

    def test_lost_chunk_never_executes_partial_script(self):
        self.pty.drop_chunk = True
        rc, output = self.run_command('#' + 'x' * 800 + '\ntouch ran; echo unsafe')
        self.assertNotEqual(rc, 0)
        self.assertEqual(output, b'')
        self.assertFalse((self.pty.root / 'ran').exists())

    def test_no_ready_no_command(self):
        self.pty.no_ready = True
        self.assertEqual(self.run_command('echo unsafe'), (124, b''))
        self.assertEqual(len(self.pty.lines), 1)

    def test_incomplete_frame_never_releases_partial_output(self):
        self.pty.no_footer = True
        self.assertEqual(self.run_command('echo partial'), (124, b''))


if __name__ == '__main__':
    unittest.main(verbosity=2)
