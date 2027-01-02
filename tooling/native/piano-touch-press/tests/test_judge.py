#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""judge.py on made-up recordings: a press under the old and the new rule, a slide, a rest without a press, a torn line."""
import importlib.util
import math
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location('judge', HERE / 'judge.py')
judge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(judge)


def line(i, x, press, slide=0.0):
    """Frame i of a round finger at node (x + slide, 20.3): peak 402 -> 745, spread 1.01 -> 1.29 nodes."""
    at, peak, s = x + slide, 402 + 343 * press, 1.01 + 0.28 * press
    row, col = 20, round(at)
    nodes = [int(peak * math.exp(-((col + c - at) ** 2 + (r - 0.3) ** 2) / (2 * s * s))) for r in range(-4, 5) for c in range(-4, 5)]
    px, py = round((at + 0.5) * 53.333), round(20.8 * 53.4)
    return f"{i} {1000 + i * 8} 3 1 {px} {py} {px} {py} {max(nodes)} {9 + int(12 * press)} 3000 {row} {col} {','.join(map(str, nodes))}"


def run(lines):
    with tempfile.TemporaryDirectory() as d:
        path = Path(d) / 'press.txt'
        path.write_text('\n'.join(lines) + '\n', encoding='ascii')
        r = subprocess.run([sys.executable, '-B', str(HERE / 'judge.py'), str(path)], capture_output=True, text=True, check=False)
        return r.returncode, r.stdout + r.stderr


def presses(i):
    return max(0.0, math.sin(i / 40))


class Judge(unittest.TestCase):
    def test_a_press_that_holds(self):
        code, text = run([line(i, 30.45, presses(i)) for i in range(1, 500)])
        self.assertEqual(code, 0, text)
        self.assertIn('given to macOS:     moved 0.00 mm', text)
        old = float(text.split('the rule of v1.3.7: moved ')[1].split()[0])
        self.assertGreater(old, 1.0)

    def test_a_slide(self):
        code, text = run([line(i, 30.45, presses(i), i / 1000) for i in range(1, 500)])
        self.assertEqual(code, 1, text)

    def test_no_press(self):
        code, text = run([line(i, 30.45, 0) for i in range(1, 500)])
        self.assertEqual(code, 2, text)
        self.assertIn('no press', text)

    def test_steps_back(self):
        self.assertEqual(judge.movement([(0, 0), (3, 0), (3, 0), (0, 0), (0, 2), (1, 2)])[2], 1)
        self.assertEqual(judge.movement([(0, 0), (1, 0), (2, 1), (2, 3)])[2], 0)

    def test_torn_and_short(self):
        self.assertEqual(judge.frames(line(1, 30, 0)[:60] + '\n\n'), [])
        self.assertEqual(run([line(i, 30, presses(i)) for i in range(1, 50)])[0], 2)


if __name__ == '__main__':
    unittest.main()
