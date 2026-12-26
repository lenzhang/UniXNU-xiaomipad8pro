#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare what the GPU sees in two PIANO_PHASE3_HOST_IB_TREE_OUT files (DirectBundleInterposer.cpp dumpIbTree).

usage: register_state_diff.py BEFORE AFTER [--max-report N]

ib_tree_diff.py compares words. This one lets two builds write their registers in another order, or leave out writes that
change nothing, and compares what every other packet finds: per command buffer the same commands (PKT7) in the same order
with the same payload, and before each of them, and at the buffer's end, the same registers written with the same values.
Draws, clears, resolves and events are commands, so each executes with the registers it had before.

GPU addresses: the host's fake kernel places buffer objects differently in every run. Two address pairs (lo, hi & 0x1ffff)
are equal when they name the same byte of corresponding buffer objects. The first pair met decides which objects
correspond, one to one within a job (the 'J' table).

Prints "REGISTER STATE EQUAL jobs=J commands=C draws=D words before=W after=W" and exits 0, or each kind of difference
with its count and first place, and exits 1.
"""
import bisect
import sys
from collections import Counter

sys.path.insert(0, __file__.rsplit("/", 1)[0] if "/" in __file__ else ".")
from ib_tree_diff import read_jobs  # noqa: E402

INDIRECT_BUFFER = {0x3F, 0x57}  # Their size word follows the callee's length.
DRAWS = {0x22, 0x28, 0x29, 0x2A, 0x36, 0x38}
ADDRESS_HIGH = 0x1FFFF


def commands(words):
    """(opcode, payload, registers written since the last command) per PKT7; opcode None at the end."""
    at, written = 0, {}
    while at < len(words):
        header = words[at]
        if header >> 28 == 4:
            count, base = header & 0x7F, header >> 8 & 0x3FFFF
            for k in range(count):
                written[base + k] = words[at + 1 + k]
        elif header >> 28 == 7:
            count = header & 0x3FFF
            yield header >> 16 & 0x7F, words[at + 1:at + 1 + count], written
            written = {}
        else:
            raise SystemExit("not a PM4 header: 0x%08x at word %d" % (header, at))
        at += 1 + count
    yield None, (), written


class Objects:
    """Which buffer object of AFTER stands for which of BEFORE."""

    def __init__(self, before, after):
        self.tables = [sorted(before), sorted(after)]
        self.starts = [[base for base, _ in table] for table in self.tables]
        self.forward, self.backward = {}, {}

    def find(self, side, lo, hi):
        address = (hi & ADDRESS_HIGH) << 32 | lo
        k = bisect.bisect_right(self.starts[side], address) - 1
        if k < 0 or address > sum(self.tables[side][k]):
            return None
        return self.tables[side][k][0], address - self.tables[side][k][0]

    def same_address(self, a, b):
        if (a[1] ^ b[1]) & ~ADDRESS_HIGH:
            return False
        p, q = self.find(0, *a), self.find(1, *b)
        if not p or not q or p[1] != q[1]:
            return False
        return self.forward.setdefault(p[0], q[0]) == q[0] and self.backward.setdefault(q[0], p[0]) == p[0]

    def same(self, a, b):
        """Two runs of words, equal but for addresses."""
        if len(a) != len(b):
            return False
        at = 0
        while at < len(a):
            if a[at] == b[at] and (at + 1 == len(a) or a[at + 1] == b[at + 1] or
                                   not self.same_address(a[at:at + 2], b[at:at + 2])):
                # Equal words may be an address too: then its objects correspond.
                if at + 1 < len(a) and a[at + 1] == b[at + 1]:
                    self.same_address(a[at:at + 2], b[at:at + 2])
                at += 1
            elif at + 1 < len(a) and self.same_address(a[at:at + 2], b[at:at + 2]):
                at += 2
            else:
                return False
        return True


def runs(registers):
    """Consecutive registers together: an address spans two."""
    run = []
    for reg in sorted(registers):
        if run and reg != run[-1] + 1:
            yield run
            run = []
        run.append(reg)
    if run:
        yield run


def compare(before, after):
    found, places, totals = Counter(), {}, Counter()

    def note(kind, where):
        found[kind] += 1
        places.setdefault(kind, where)

    for a, b in zip(before, after):
        objects = Objects(a["extents"], b["extents"])
        if len(a["ibs"]) != len(b["ibs"]):
            note("another number of command buffers", "job %d" % a["job"])
            continue
        for index, (x, y) in enumerate(zip(a["ibs"], b["ibs"])):
            totals["before"] += x[2]
            totals["after"] += y[2]
            if x[0] != y[0] or x[3] != y[3]:
                note("another buffer depth or mapping", "job %d buffer %d" % (a["job"], index))
                continue
            left, right = list(commands(x[4])), list(commands(y[4]))
            if [c[0] for c in left] != [c[0] for c in right]:
                note("other commands", "job %d buffer %d" % (a["job"], index))
                continue
            held = ({}, {})
            for k, ((opcode, p, wrote), (_, q, wrote_after)) in enumerate(zip(left, right)):
                where = "job %d buffer %d command %d (%s)" % (a["job"], index, k,
                                                              "end" if opcode is None else "0x%02x" % opcode)
                held[0].update(wrote)
                held[1].update(wrote_after)
                totals["commands"] += opcode is not None
                totals["draws"] += opcode in DRAWS
                if opcode in INDIRECT_BUFFER:
                    p, q = p[:2], q[:2]
                if not objects.same(p, q):
                    note("payload of command 0x%02x" % opcode, where)
                # Only registers one side wrote since the last command can have come to differ.
                touched = set(wrote) | set(wrote_after)
                near = {n for reg in touched for n in (reg - 1, reg, reg + 1)}
                for reg in sorted(touched):
                    if (reg in held[0]) != (reg in held[1]):
                        note("register 0x%05x written on one side" % reg, where)
                for run in runs(near & held[0].keys() & held[1].keys()):
                    if not objects.same([held[0][r] for r in run], [held[1][r] for r in run]):
                        note("value at register 0x%05x" % next(r for r in run if held[0][r] != held[1][r]), where)
    return found, places, totals


def main(arguments):
    limit = 20
    if "--max-report" in arguments:
        at = arguments.index("--max-report")
        limit = int(arguments[at + 1])
        arguments = arguments[:at] + arguments[at + 2:]
    if len(arguments) != 2:
        raise SystemExit(__doc__)
    before, after = read_jobs(arguments[0]), read_jobs(arguments[1])
    if len(before) != len(after) or not before:
        print("REGISTER STATE DIFFERENT: %d jobs before, %d after" % (len(before), len(after)))
        return 1
    found, places, totals = compare(before, after)
    print("REGISTER STATE %s jobs=%d commands=%d draws=%d words before=%d after=%d" % (
        "DIFFERENT" if found else "EQUAL", len(before), totals["commands"], totals["draws"], totals["before"],
        totals["after"]))
    for kind, count in found.most_common(limit):
        print("  %6d  %s, first at %s" % (count, kind, places[kind]))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
