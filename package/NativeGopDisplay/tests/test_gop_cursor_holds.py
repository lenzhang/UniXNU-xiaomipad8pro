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
    "bool __attribute__((noinline)) NativeGopDisplay::cursorHoldIndependent(",
    "IOMFBSwapIORequest *NativeGopDisplay::unlinkQueuedSwap_gated(",
    "void __attribute__((noinline)) NativeGopDisplay::drainFenceCursor_gated(",
    "void NativeGopDisplay::observeVblankStamp_gated(",
    "bool NativeGopDisplay::hasQueuedBase(",
    "uint64_t __attribute__((noinline)) NativeGopDisplay::cursorCommitDeadline(",
    "gophold::Verdict NativeGopDisplay::holdDefers(",
    "NativeGopDisplay::SwapDrain __attribute__((noinline)) NativeGopDisplay::drainSwaps_gated(",
    "void NativeGopDisplay::invalidateCursorHoldImage(",
    "bool NativeGopDisplay::cursorCanOutliveBase(",
    "void NativeGopDisplay::openFenceCursor(",
    "uint64_t __attribute__((noinline)) NativeGopDisplay::serviceFenceCursor(",
    "void NativeGopDisplay::closeFenceCursor(",
    "void NativeGopDisplay::takeFenceCursor(",
    "void __attribute__((noinline)) NativeGopDisplay::releaseHeldCursor(",
    "uint64_t NativeGopDisplay::nextFenceCursorCutoff(",
    "bool NativeGopDisplay::waitGpuFence(",
    "bool NativeGopDisplay::readGpuFenceSequence(",
    "uint32_t NativeGopDisplay::querySurfaceFence(",
    "uint64_t NativeGopDisplay::pickSurfaceFence(",
    "bool NativeGopDisplay::checkSurfaceFence(",
    "gopfence::Acquire NativeGopDisplay::waitDirectFallback(",
    "gopfence::Acquire NativeGopDisplay::waitJobFence(",
    "gopfence::Acquire NativeGopDisplay::waitProducerFence(",
    "gopfence::WorkerAcquire __attribute__((noinline)) NativeGopDisplay::acquireWorkerFence(",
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
# A base dropped without a fence wait still gives its position to DMA4, while the job holds the glyph and outside a capture write.
dropped = worker.index("releaseHeldCursor()")
assert worker.rindex("fCapture.finishWrite()", 0, dropped) < worker.index("finishJob(fBusy, &done") < dropped < worker.index("releaseJob(job);", dropped)

with tempfile.TemporaryDirectory(prefix="gop-cursor-holds-") as temp:
    source = Path(temp) / "cursor_holds.cpp"
    source.write_text('#include "cursor_hold_fixture.h"\n' + "\n".join(bodies))
    binary = source.with_suffix("")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", tests, source, "-o", binary], check=True)
    subprocess.run([binary], check=True)
