#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Names the swaps of a tablet's front-end recording (PFR1): which surface each one put on the display.

usage: annotate_scanout.py RECORDING OUT

The front end never sees a swap (they go through IOMobileFramebuffer), so a recording holds none, and whether a frame gets a display
hold depends on them. This writes OUT with `swap CB TEX` lines, marked `swaps=inferred` in the header, only where the recording leaves
no choice:
  - every synchronous buffer renders or copies into exactly one IOSurface texture;
  - one that several buffers in a row write is one frame, swapped after the last of them;
  - a surface written in one such run only is not swapped: it may be a picture for another reader.
Prints one line of what it did. A recording it cannot name swaps for is refused with exit 3 and no OUT; one that already names them, or
has no synchronous buffer, is copied as it is.
"""
import sys
from collections import Counter, defaultdict
from itertools import groupby
from pathlib import Path


class Ambiguous(Exception):
    pass


def written(line, encoders):
    """(command buffer, texture) for every texture the line writes."""
    if line[0] == "render":
        for field in line[5:]:
            name, _, value = field.partition("=")
            if name[0] in "cds" and value:
                ids = value.split(",")
                for texture in [ids[0]] + ids[3:4]:
                    if texture != "0":
                        yield line[2], texture
    elif len(line) > 3 and line[0][1:].isdigit() and line[1] in ("ctt", "cbt"):
        yield encoders.get(line[0]), line[3]


def annotate(text):
    """The recording with its swaps, and a summary; raises Ambiguous."""
    rows = text.splitlines()
    header = rows[0].split()
    lines = [row.split() for row in rows]
    if any(field.startswith("swaps=") for field in header):
        return text, "swaps: the recording names them"
    surfaces, encoders, targets, commits = set(), {}, defaultdict(set), []
    for at, line in enumerate(lines):
        if not line or line[0].startswith("#"):
            continue
        if line[0] in ("tex", "htex") and line[-1] == "1":
            surfaces.add(line[1])
        elif line[0] in ("render", "blit"):
            encoders["e" + line[1]] = line[2]
        elif line[0] == "commit" and line[2] == "1":
            commits.append((at, line[1]))
        for buffer, texture in written(line, encoders):
            if texture in surfaces:
                targets[buffer].add(texture)
    if not commits:
        return text, "swaps: no synchronous buffer"
    unclear = sum(len(targets[buffer]) != 1 for _, buffer in commits)
    if unclear:
        raise Ambiguous(f"{unclear} of {len(commits)} synchronous buffers do not write exactly one surface")
    runs = []
    for texture, run in groupby(commits, key=lambda commit: next(iter(targets[commit[1]]))):
        runs.append((texture, *list(run)[-1]))
    count = Counter(texture for texture, _, _ in runs)
    swaps = {at: f"swap {buffer} {texture}" for texture, at, buffer in runs if count[texture] > 1}
    out = [rows[0] + " swaps=inferred"]
    for at, row in enumerate(rows[1:], 1):
        if lines[at] and lines[at][0] == "eof":
            row = " ".join(["eof", str(int(lines[at][1]) + len(swaps)), *lines[at][2:]])
        out.append(row)
        if at in swaps:
            out.append(swaps[at])
    return "\n".join(out) + "\n", (
        f"swaps: {len(swaps)} inferred from {len(commits)} synchronous buffers in {len(runs)} runs, "
        f"{sum(n > 1 for n in count.values())} surfaces swapped, {sum(n == 1 for n in count.values())} written in one run only")


def main(argv):
    if len(argv) != 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    try:
        text, summary = annotate(Path(argv[1]).read_text())
    except Ambiguous as reason:
        print(f"swaps: not named: {reason}")
        return 3
    Path(argv[2]).write_text(text)
    print(summary)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
