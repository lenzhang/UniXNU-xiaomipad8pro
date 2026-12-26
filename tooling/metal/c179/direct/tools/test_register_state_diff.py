#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""register_state_diff.py against small streams: what it lets pass and what it must not."""
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import register_state_diff as tool  # noqa: E402
from ib_tree_diff import read_jobs  # noqa: E402

DRAW, EVENT, CALL = 0x38, 0x46, 0x3F
CODE, DATA = 0x1_0000_0000, 0x1_0010_0000


def regs(first, *values):
    return [4 << 28 | first << 8 | len(values), *values]


def command(opcode, *payload):
    return [7 << 28 | opcode << 16 | len(payload), *payload]


def address(at):
    return at & 0xFFFFFFFF, at >> 32


def recorded(words, move=0, objects=((CODE, 0x1000), (DATA, 0x1000))):
    """The jobs of a file with one job of one buffer; `move` shifts every buffer object."""
    data = b"J" + struct.pack("<QII", 1, 1, len(objects))
    for base, size in objects:
        data += struct.pack("<QQ", base + move, size)
    data += b"I" + struct.pack("<IQI", 0, 0x5000, len(words)) + b"\1" + struct.pack("<%dI" % len(words), *words)
    with tempfile.NamedTemporaryFile() as file:
        file.write(data)
        file.flush()
        return read_jobs(file.name)


class RegisterStateDiffTests(unittest.TestCase):
    BASE = regs(0x8000, 1, 2) + regs(0x9000, *address(CODE)) + command(DRAW, 3) + regs(0x8001, 5) + command(EVENT, 4)

    def kinds(self, after, before=None, move=0):
        found, _, _ = tool.compare(recorded(before or self.BASE), recorded(after, move))
        return sorted(found)

    def test_equal(self):
        self.assertEqual(self.kinds(self.BASE), [])

    def test_order_and_redundant_writes_do_not_matter(self):
        after = (regs(0x9000, *address(CODE)) + regs(0x8001, 2) + regs(0x8000, 1) + command(DRAW, 3) +
                 regs(0x8000, 1, 5) + command(EVENT, 4))
        self.assertEqual(self.kinds(after), [])

    def test_moved_objects(self):
        move = 0x200000
        after = [w for w in self.BASE]
        after[after.index(CODE & 0xFFFFFFFF, 4)] = (CODE + move) & 0xFFFFFFFF
        self.assertEqual(self.kinds(after, move=move), [])

    def test_another_object_or_offset(self):
        for place in (DATA, CODE + 16):
            before = self.BASE + regs(0x9002, *address(CODE)) + command(EVENT, 4)
            after = self.BASE + regs(0x9002, *address(place)) + command(EVENT, 4)
            self.assertEqual(self.kinds(after, before), ["value at register 0x09002"], hex(place))

    def test_stale_and_missing_register(self):
        stale = regs(0x8000, 1, 2) + regs(0x9000, *address(CODE)) + command(DRAW, 3) + command(EVENT, 4)
        self.assertIn("value at register 0x08001", self.kinds(stale))
        missing = regs(0x8000, 1) + regs(0x9000, *address(CODE)) + command(DRAW, 3) + regs(0x8001, 5) + command(EVENT, 4)
        self.assertEqual(self.kinds(missing), ["register 0x08001 written on one side"])

    def test_a_late_write(self):
        after = regs(0x8000, 1, 2) + regs(0x9000, *address(CODE)) + command(DRAW, 3) + command(EVENT, 4) + regs(0x8001, 5)
        self.assertIn("value at register 0x08001", self.kinds(after))

    def test_a_write_after_the_last_command(self):
        self.assertEqual(self.kinds(self.BASE + regs(0x8000, 9)), ["value at register 0x08000"])

    def test_commands(self):
        self.assertEqual(self.kinds(self.BASE + command(EVENT, 4)), ["other commands"])
        after = self.BASE[:-1] + [6]
        self.assertEqual(self.kinds(after), ["payload of command 0x46"])

    def test_the_size_of_a_shorter_callee(self):
        before, after = (self.BASE + command(CALL, *address(DATA), size) for size in (40, 30))
        self.assertEqual(self.kinds(after, before), [])


if __name__ == "__main__":
    unittest.main()
