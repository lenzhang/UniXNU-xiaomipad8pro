#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Which executor computed each reply that ane_client_probe got, by the bytes of the outputs.

usage: judge_runs.py CPU.txt DSP.txt RUN.txt [PATTERN]
CPU.txt, DSP.txt: the client's text with the helper on the CPU alone and with a healthy DSP, same model and inputs. RUN.txt:
the run to judge. Prints one letter per evaluation, c (the CPU's bytes), d (the DSP path's bytes) or X (neither, or an
error). PASS: every evaluation is c or d and, with PATTERN (a regular expression), the letters match it. Exit 0 / 1."""
import re
import sys


def replies(path):
    return re.findall(r"^evaluate \d+ ok=(\d) .*outputs=([0-9a-f]{16})$", open(path, errors="replace").read(), re.M)


def main(argv):
    if len(argv) not in (4, 5):
        sys.exit(__doc__)
    known = [{d for ok, d in replies(p) if ok == "1"} for p in argv[1:3]]
    if [len(k) for k in known] != [1, 1] or known[0] == known[1]:
        print("FAIL references: %d CPU and %d DSP digests, one of each and different ones are needed" % (len(known[0]), len(known[1])))
        return 1
    got = replies(argv[3])
    letters = "".join("X" if ok != "1" else "c" if d in known[0] else "d" if d in known[1] else "X" for ok, d in got)
    good = bool(got) and "X" not in letters and (len(argv) < 5 or re.fullmatch(argv[4], letters) is not None)
    print("%s %d evaluations: %s" % ("PASS" if good else "FAIL", len(got), letters))
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
