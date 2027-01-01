#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the production hold classifier and queue drain with an eager worker."""

import os
from pathlib import Path
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = (tests.parent / "NativeGopDisplay.cpp").read_text()
methods = (
    "uint64_t NativeGopDisplay::cursorWaitSlice(", "void NativeGopDisplay::showWaitingCursor(",
    "bool __attribute__((noinline)) NativeGopDisplay::cursorHoldIndependent(",
    "IOMFBSwapIORequest *NativeGopDisplay::unlinkQueuedSwap_gated(",
    "gophold::Verdict NativeGopDisplay::holdDefers(",
    "NativeGopDisplay::SwapDrain __attribute__((noinline)) NativeGopDisplay::drainSwaps_gated(",
    "void NativeGopDisplay::admitProgrammed(",
    "uint64_t NativeGopDisplay::shownPeriodNs(",
    "void NativeGopDisplay::stageFrameInfo_gated(",
    "bool NativeGopDisplay::completeInFlight(",
    "void NativeGopDisplay::discardInFlight(",
    "void NativeGopDisplay::finishRequest(",
)
bodies = []
for method in methods:
    start = driver.index(method)
    bodies.append(driver[start:driver.index("\n}", start) + 2])

startup = driver.split("IOReturn NativeGopDisplay::swap_begin_gated()", 1)[1].split("drainSwaps_gated(pacedPeriod)", 1)[0]
assert "if (!presentationOnline())" in startup
assert "fPowerPublished && !fPowerPublishedOn" in startup
mode = driver.split("IOReturn NativeGopDisplay::applyDynamicMode(", 1)[1].split("\n}", 1)[0]
assert mode.index("pausePresentation(true)") < mode.index("invalidateCursorHoldImage()") < mode.index("switchMode(")
power = driver.split("void NativeGopDisplay::publishDisplayPower(", 1)[1].split("\n}", 1)[0]
assert power.index("invalidateCursorHoldImage()") < power.index("sendCursor(dpu, cursor)")
worker = driver.split("void NativeGopDisplay::copyLoop()", 1)[1].split("\n}", 1)[0]
assert worker.index("traceBegin(job.serial)") < worker.index("acquireWorkerFence(job, fenceRoute)")
with tempfile.TemporaryDirectory(prefix="gop-cursor-holds-") as temp:
    source = Path(temp) / "cursor_holds.cpp"
    source.write_text('#include "cursor_hold_fixture.h"\n' + "\n".join(bodies))
    binary = source.with_suffix("")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", tests, source, "-o", binary], check=True)
    subprocess.run([binary], check=True)
