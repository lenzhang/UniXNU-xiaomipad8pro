#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""libpiano_npu_skel.so: it builds from this folder's sources, the same bytes each time and from another folder, and
check-skel.py takes it and refuses files the DSP's loader would not. What the operators compute is tested in
../../anehelper/tests/test_anenpu.py. Needs clang's hexagon target and ld.lld; without them the cases fail, they are not skipped."""
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SKEL = Path(__file__).resolve().parents[1]


def build(folder, out, **env):
    return subprocess.run(["bash", str(folder / "build-skel.sh"), str(out)], capture_output=True, text=True, **env)


class Skeleton(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.t = Path(cls.tmp.name)
        cls.so = cls.t / "a" / "libpiano_npu_skel.so"
        r = build(SKEL, cls.so)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr)
        cls.said, cls.blob = r.stdout, cls.so.read_bytes()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def check(self, blob):
        f = self.t / "changed.so"
        f.write_bytes(blob)
        r = subprocess.run([sys.executable, "-I", str(SKEL / "check-skel.py"), str(f)], capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def headers(self):
        off, count = struct.unpack_from("<I", self.blob, 28)[0], struct.unpack_from("<H", self.blob, 44)[0]
        return [(off + 32 * i, struct.unpack_from("<8I", self.blob, off + 32 * i)) for i in range(count)]

    def test_is_what_the_loader_takes(self):
        self.assertRegex(self.said, r"check-skel: \d+ bytes, Hexagon v73, 3 exports, \d+ symbols from the shell")
        self.assertEqual(self.blob[:7], b"\x7fELF\x01\x01\x01")
        kind, machine = struct.unpack_from("<HH", self.blob, 16)
        self.assertEqual((kind, machine), (3, 164))
        self.assertEqual(self.so.stat().st_mode & 0o777, 0o644)
        self.assertEqual(self.check(self.blob)[0], 0)
        print(self.said.strip())

    def test_the_same_bytes_from_another_folder(self):
        other = self.t / "other place"
        shutil.copytree(SKEL, other, ignore=shutil.ignore_patterns("tests", "__pycache__"))
        r = build(other, self.t / "b.so")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual((self.t / "b.so").read_bytes(), self.blob)
        for private in (str(Path.home()).encode(), str(SKEL).encode(), b"/opt/homebrew", b"clang version"):
            self.assertNotIn(private, self.blob)

    def test_refuses_what_the_loader_would(self):
        def put(at, form, *values):
            b = bytearray(self.blob)
            struct.pack_into(form, b, at, *values)
            return bytes(b)
        dyn = next(h for _, h in self.headers() if h[0] == 2)
        text = next(at for at, h in self.headers() if h[0] == 1 and h[6] & 1)
        tags = {struct.unpack_from("<I", self.blob, dyn[1] + 8 * i)[0]: dyn[1] + 8 * i for i in reversed(range(dyn[4] // 8))}
        jump = struct.unpack_from("<I", self.blob, tags[23] + 4)[0]
        load = [h for _, h in self.headers() if h[0] == 1]
        where = next(h[1] + jump - h[2] for h in load if h[2] <= jump < h[2] + h[4])
        cases = [("machine", put(18, "<H", 183), "not Hexagon"), ("kind", put(16, "<H", 2), "not a shared object"), ("64 bit", put(4, "<B", 2), "ELF32"),
                 ("v68", put(36, "<I", 0x68), "not v73"), ("writable text", put(text + 24, "<I", 7), "loadable segments"),
                 ("no hash", put(tags[4], "<I", 0x6ffffef5), "SysV hash"), ("needs a library", put(tags[4], "<I", 1), "another library"),
                 ("text relocation", put(tags[4], "<I", 22), "text relocations"), ("relocation", put(where + 4, "<B", 99), "relocation kind 99"),
                 ("unknown symbol", self.blob.replace(b"\0qurt_hvx_lock\0", b"\0qurt_hvx_loop\0"), "does not export: qurt_hvx_loop"),
                 ("entry", self.blob.replace(b"\0x1e_npu_skel_handle_invoke\0", b"\0x1e_npu_skel_handle_invokf\0"), "not exported"),
                 ("interface", self.blob.replace(b"file:///libpiano_npu", b"file:///libother_npu"), "interface string"),
                 ("cut short", self.blob[:len(self.blob) // 3], ""), ("empty", b"", ""), ("this Mac's own", Path("/bin/ls").read_bytes(), "")]
        for name, blob, why in cases:
            with self.subTest(name):
                self.assertNotEqual(blob, self.blob)
                status, said = self.check(blob)
                self.assertEqual(status, 1, said)
                self.assertIn(why, said)

    def test_without_a_compiler_it_says_so(self):
        src = (SKEL / "build-skel.sh").read_text()
        self.assertEqual(len(re.findall(r"\|\|\n? *\{ echo \"build-skel: no ", src)), 2)
        # A failed build leaves no file.
        broken = self.t / "broken"
        shutil.copytree(SKEL, broken, ignore=shutil.ignore_patterns("tests", "__pycache__"))
        (broken / "npu_skel.c").write_text((SKEL / "npu_skel.c").read_text() + "\nextern int not_there(void); int also(void) { return not_there(); }\n")
        r = build(broken, self.t / "c.so")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("does not export: not_there", r.stderr)
        self.assertFalse((self.t / "c.so").exists())


if __name__ == "__main__":
    unittest.main()
