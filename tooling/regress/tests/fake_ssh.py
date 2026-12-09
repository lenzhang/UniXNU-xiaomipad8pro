#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for ssh in the read-back tests; a test copies it under the name `ssh` and points PAD_INSTALL_SSH at it.

REGRESS_FAKE_SSH names a JSON list of [KEY, OUT, RC, SLEEP, TIMES]: the first entry that is not used up (TIMES calls, or
every call when null) and whose KEY is part of the remote command answers with OUT and exit status RC, after SLEEP
seconds. "{host_now}" in OUT is the host's seconds and "{ago:N}" that less N. Every call is appended to the JSON-lines
file REGRESS_FAKE_CALLS with the remote command and what arrived on standard input (the sudo credential, when the
caller sends one)."""
import json
import os
import re
import sys
import time


def main():
    command = sys.argv[-1]
    given = sys.stdin.read()
    with open(os.environ["REGRESS_FAKE_CALLS"], "a") as handle:
        handle.write(json.dumps({"command": command, "stdin": given}) + "\n")
    entries = json.load(open(os.environ["REGRESS_FAKE_SSH"]))
    left = os.environ["REGRESS_FAKE_LEFT"]   # the used-up TIMES counts, one file per run
    counts = json.load(open(left)) if os.path.exists(left) else {}
    for index, (key, out, rc, sleep, times) in enumerate(entries):
        if counts.get(str(index), 0) == times or key not in command:
            continue
        counts[str(index)] = counts.get(str(index), 0) + 1
        with open(left, "w") as handle:
            json.dump(counts, handle)
        if sleep:
            time.sleep(sleep)
        now = int(time.time())
        out = out.replace("{host_now}", str(now))
        sys.stdout.write(re.sub(r"\{ago:(\d+)\}", lambda match: str(now - int(match[1])), out))
        return rc
    sys.stderr.write(f"fake ssh: no entry for {command!r}\n")
    return 99


if __name__ == "__main__":
    sys.exit(main())
