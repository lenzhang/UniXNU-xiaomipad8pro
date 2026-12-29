# SPDX-License-Identifier: BSD-2-Clause-Patent
"""How fast this Mac is right now, for the suites whose cases have time limits.

A suite measures at its start, several times, what its cases depend on: a child's start until it is "up", and a small
network from the create or the request until the answer (a child's start, the build and a run in it). The worst of them,
over the time that the cases' limits were made for, is the factor (1 at least); every limit and every wait is its base times that
factor. A Mac that needs more than kMost times that long says nothing about the helper: the run is then VOID (its own exit
status), neither passed nor failed. The bound is where the helper's own limits (20 s for a start, 10 s for a run), which
no case changes, would come near the measured times too.

ANEHELPER_TEST_SLOW=START_MS:BUILD_MS:RUN_MS (read by hostbuild.py and tests/slow_child.c only) makes the test builds of the
children late at these points, to try all this without loading the Mac."""
import re
import sys

kTimes, kMost, kVoid = 5, 40, 75
UP, WORK = 0.05, 0.06                   # seconds the base limits were made for: a sixth of the shortest (0.3 s, 0.4 s); a quiet Mac needs half of that


class Pace:
    def __init__(self, run, up=UP, work=WORK):
        """run(): the simulator's output for one healthy create and request."""
        self.up = self.work = 0.0
        run()                           # not counted: the system checks a new program at its first start
        for _ in range(kTimes):
            out = run()
            if re.search("not ready in time|no answer in time", out):
                void("a healthy child did not keep the helper's own limits")
            starts = [float(s) for s in re.findall(r"(?m)^\S+ up: child pid=\d+ after ([\d.]+) s ", out)]
            took = [float(ms) / 1e3 for ms in re.findall(r"(?m)^(?:create pid=.* status=0x0 .* ms=|took round=0 ms=)([\d.]+)", out)]
            assert starts and len(took) == 2, out
            self.up, self.work = max([self.up] + starts), max([self.work] + took)
            self.factor = max(1.0, self.up / up, self.work / work)
            if self.factor > kMost:
                break
        said = "child up after %.2f s, network answered after %.3f s (worst of %d), factor %.2f of at most %d" % (self.up, self.work, kTimes, self.factor, kMost)
        if self.factor > kMost:
            void(said)
        print("pace:", said, file=sys.stderr, flush=True)

    def limit(self, base):
        """A time limit in seconds that a healthy child keeps with room to spare."""
        return round(base * self.factor, 3)

    def wait(self, seconds, needs):
        """A time that is long already, for something that needs only so much of it on a quiet Mac."""
        return round(max(seconds, needs * self.factor), 3)


def void(why):
    print("VOID: host too slow: " + why, file=sys.stderr, flush=True)
    raise SystemExit(kVoid)             # not an Exception: unittest lets it through
