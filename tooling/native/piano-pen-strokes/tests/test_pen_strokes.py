#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The made-up pen's text, the verdict, the one-file script and its refusals."""
import pathlib
import subprocess
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent


class PenStrokes(unittest.TestCase):
    def test_host(self):
        with tempfile.TemporaryDirectory() as work:
            program = f"{work}/host"
            subprocess.run(["xcrun", "clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            str(HERE / "strokes_host.cpp"), "-o", program], check=True)
            self.assertIn("PASS pen strokes", subprocess.run([program], check=True, capture_output=True, text=True).stdout)

    def test_one_file(self):
        text = subprocess.run(["bash", str(HERE.parent / "make-run.sh")], check=True, capture_output=True, text=True).stdout
        self.assertNotIn("pictures_b64=''", text)
        with tempfile.TemporaryDirectory() as work:
            script = pathlib.Path(work, "one.sh")
            script.write_text(text)
            subprocess.run(["bash", "-n", str(script)], check=True)
            refused = subprocess.run(["bash", str(script)], capture_output=True, text=True)
            self.assertEqual((refused.returncode, refused.stderr[:7]), (2, "NO WORD"))


if __name__ == "__main__":
    unittest.main()
