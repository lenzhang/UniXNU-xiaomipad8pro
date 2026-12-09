#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""No harness or tool writes persistent pmset timers (defaults-audit C8, 2026-12-09).

    python3 tooling/regress/pmset_guard.py ROOT [ROOT ...]     exit 1 and one line per hit

A test once ran `pmset -a sleep 0 displaysleep 0 disksleep 0` on a pad: pmset stores that in powerd's settings on the Data
store, so it outlived the test and became "the owner's timers" (piano-pmset-defaults then skipped the source). A test keeps
the pad awake with a hold that ends with it (`caffeinate -dimsu -t RUN_S` or `-w PID`), never with a timer.
A hit is a command line (not a comment) that sets sleep, displaysleep or disksleep to a number with pmset. Allowed: a line
that carries the marker `pmset-restore` (a path that puts the macOS stock values back).
"""
import os
import re
import sys

WRITE = re.compile(r"\bpmset(?:\s+-[abcu])?(?:\s+[a-z]+\s+\d+)*\s+(?:sleep|displaysleep|disksleep)\s+\d+")
SKIP_DIRS = {".git", "out", "node_modules", "__pycache__"}
TEXT = (".sh", ".py", ".spec", ".command", ".zsh", ".bash", ".plist", ".toml", "")


def hits(root):
    for folder, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        for name in files:
            if os.path.splitext(name)[1] not in TEXT:
                continue
            path = os.path.join(folder, name)
            try:
                if os.path.getsize(path) > 2_000_000:
                    continue
                with open(path, errors="ignore") as handle:
                    lines = handle.read().splitlines()
            except OSError:
                continue
            for number, line in enumerate(lines, 1):
                code = line.strip()
                if code.startswith("#") or "pmset-restore" in code:
                    continue
                if WRITE.search(code):
                    yield f"{path}:{number}: {code[:160]}"


def main(argv):
    found = [hit for root in argv for hit in hits(root)]
    for hit in found:
        print(hit)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
