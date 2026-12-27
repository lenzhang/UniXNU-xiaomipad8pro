# SPDX-License-Identifier: MIT
"""Host tests with synthetic directory records (no AIR or system data)."""
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
DISCOVER = TOOLS / "corpus/inventory.py"


def container(*entries):
    directory = b""
    for symbol, kind in entries:
        name = symbol.encode() + b"\0"
        tags = b"NAME" + struct.pack("<H", len(name)) + name + b"TYPE\1\0" + bytes([kind]) + b"ENDT"
        directory += struct.pack("<I", len(tags) + 4) + tags
    header = bytearray(88)
    header[:8] = b"MTLB\0\0\2\0"
    struct.pack_into("<QQQ", header, 16, 92 + len(directory), 88, len(directory))
    return bytes(header) + struct.pack("<I", len(entries)) + directory


class System(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.work = Path(work.name)
        self.root = self.work / "system"
        self.root.mkdir()
        self.a = self.root / "A/default.metallib"
        self.a.parent.mkdir()
        self.a.write_bytes(container(("shared", 0), ("shared", 1), ("shared", 1), ("repair", 2)))

    def invoke(self, *args, status=0):
        run = subprocess.run([sys.executable, "-B", *args], capture_output=True, text=True)
        self.assertEqual(run.returncode, status, run.stdout + run.stderr)
        return run.stdout

    def scan(self, status=0):
        path = self.work / "manifest.json"
        self.invoke(DISCOVER, "--root", self.root, "--out", path, status=status)
        self.assertNotIn(str(self.work), path.read_text())
        return json.loads(path.read_text())

    def test_discovery(self):
        self.assertNotIn("/A/default.metallib", (TOOLS / "corpus/libraries.txt").read_text())
        (self.root / "B").mkdir()
        (self.root / "B/default.metallib").write_bytes(self.a.read_bytes())
        (self.work / "outside.metallib").write_bytes(self.a.read_bytes())
        (self.root / "link.metallib").symlink_to(self.work / "outside.metallib")
        embedded = container(("embedded", 2))
        (self.root / "dyld_shared_cache_arm64e.01.data").write_bytes(b"stub" + embedded + embedded)
        manifest = self.scan()
        self.assertEqual(manifest, self.scan())
        libs = manifest["libraries"]
        self.assertEqual(len(libs), 4)
        self.assertEqual(len({lib["table"] for lib in libs}), 4)
        self.assertEqual(libs[0]["sha256"], libs[1]["sha256"])
        self.assertEqual([lib["offset"] for lib in libs[2:]], [4, 4 + len(embedded)])
        self.assertEqual(libs[0]["entries"][:3], [["shared", 0], ["shared", 1], ["shared", 1]])

    def test_directory_loss(self):
        (self.root / "empty.metallib").write_bytes(b"")
        (self.root / "zero.metallib").write_bytes(container())
        (self.root / "cut.metallib").write_bytes(self.a.read_bytes()[:-1])
        (self.root / "dyld_shared_cache_arm64e").write_bytes(b"stub" + container())
        libs = self.scan(1)["libraries"]
        self.assertEqual([lib["state"] for lib in libs], ["ok", "parse-loss", "parsed-zero", "empty", "parsed-zero"])
        self.assertEqual(libs[1]["count"], 4)
