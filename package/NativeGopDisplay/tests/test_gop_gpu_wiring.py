#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the real call sites in addition to the scripted presenter transport."""

from pathlib import Path
import os
import subprocess
import sys

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

ROOT = Path(__file__).resolve().parents[3]
REV = sys.argv[1] if len(sys.argv) > 1 else None


def source(path):
    if REV:
        return subprocess.check_output(["git", "show", f"{REV}:{path}"], env=GIT_ENV, cwd=ROOT, text=True)
    return (ROOT / path).read_text()


def ordered(code, *markers):
    for marker in markers:
        index = code.find(marker)
        assert index >= 0, f"missing or out-of-order call: {marker}"
        code = code[index + len(marker):]


def main():
    display = source("package/NativeGopDisplay/NativeGopDisplay.cpp")
    # The frame timeline's two points at the family's gate; test_gop_frame_trace.py runs the others.
    ordered(display.split("IOReturn NativeGopDisplay::swap_submit(", 1)[1].split("\n}", 1)[0],
            "kPianoTraceSwapSubmit, id, gophold::newest()", "IOMobileFramebufferLegacy::swap_submit(")
    ordered(display.split("void NativeGopDisplay::prepareProgrammed(", 1)[1].split("\n}", 1)[0], "job.serial = ++fPipe.serial",
            "kPianoTraceSwapProgram, at<uint32_t>(swap, kSwapID), job.fenced ? job.fence : 0, uint32_t(job.serial)",
            "admitProgrammed(swap, change)")
    # W-260's deciding read: the target and the actual pacing decision precede either return, without changing that decision.
    ordered(display.split("bool NativeGopDisplay::deferTimedPresent(", 1)[1].split("\n}", 1)[0],
            "const auto decision = goptimed::decide(requested, clock)", "goptimed::traceFields(requested, decision, phased)",
            "kPianoTraceSwapPace, at<uint32_t>(swap, kSwapID), trace.requested, trace.decision",
            "if (!goptimed::deferred(decision))")
    run_job = display.split("bool NativeGopDisplay::runJob(", 1)[1].split("bool NativeGopDisplay::directProducerReady(", 1)[0]
    ordered(run_job, "runCursorJob(", "if (plan.tryFlip && frameCovered && dpuFlip(base, &request, frameCovered))",
            "if (!*flipped && plan.count)",
            "gopgpu::present(", "copy == gopgpu::Result::gpu", "compose(glyph,",
            "compose(plan,", "dpuFlip(nullptr", "commitJob(")
    copy_loop = display.split("void NativeGopDisplay::copyLoop()", 1)[1].split("NativeGopDisplay::surfaceBytes(", 1)[0]
    assert 'append("", "flip-withheld-uncovered", &gFlipWithheldUncovered);' in display
    ordered(copy_loop, "runJob(job,", "if (fCopyStop)", "finishJob(fBusy,", "fJobDone->interruptOccurred(")
    # Tiles have their own switch, default on since pad1 Batch D (=0 rows). The layout rule takes it, so Metal and the display never differ.
    # One state for both objects of the kext: an inline variable becomes a local copy in each (tooling/k27/coalesce-weak.py).
    assert "\nextern Desktop desktop;" in source("package/NativeGopDisplay/GopDesktopTiles.h")
    assert source("package/NativeGopDisplay/NativeGOPPresenter.cpp").count("goptiles::Desktop goptiles::desktop;") == 1
    assert "goptiles::Desktop goptiles::desktop;" not in display
    packed = display.split("static gopdirect::Surface ioSurfacePackedRgb(", 1)[1].split("\n}\n", 1)[0]
    ordered(packed, "gopdirect::placeLossless(", "gopdirect::ubwcTiles(goptiles::desktop.active(),",
            "ioSurfaceCacheMode(surface)", "ioSurfaceUbwcInitialized(surface))")
    ordered(source("tooling/metal/c179/direct/DirectSurface.inc"), "return surfacePixels(", "directDesktopTiles())",
            "if (directSurfacePixels(surface).compressed())", "IOSurfaceSetValue(surface, CFSTR(SurfaceUbwcValueKeyLiteral), kCFBooleanTrue)")
    publish = source("package/PianoA830/adreno830/NativeAdrenoPublish.cpp")
    ordered(publish.split("IOReturn AGXDeviceUserClient::mount(", 1)[1], "render_server?uint32_t(proc_selfpid()):0u", "setDesktopTiles(",
            "gDisplayHandoff.call(HandoffDesktopTiles,")
    ordered(publish.split("IOReturn AGXDeviceUserClient::run(", 1)[1], "if(op==HandoffDesktopTiles)return kIOReturnUnsupported;",
            "gDisplayHandoff.call(op,")
    ordered(display, "unsigned compressed = 1;", 'PE_parse_boot_argn("native-gop-display-flip-compressed"',
            "goptiles::desktop.want(compressed != 0)")
    startup = display.split("bool NativeGopDisplay::startOnce(", 1)[1].split("void NativeGopDisplay::stop(", 1)[0]
    ordered(startup, "IOMobileFramebufferLegacy::start(provider)", "uint32_t gpuCopy = 1;",
            'PE_parse_boot_argn("sheng-fb-gpu"', "gopgpu::activate(")
    stop = display.split("void NativeGopDisplay::stop(", 1)[1].split("void NativeGopDisplay::free()", 1)[0]
    ordered(stop, "fCopyStop = true", "gopgpu::deactivate(", "stopCopies()", "OSSafeReleaseNULL(fScanoutMap)")
    build = source("tooling/k27/build-native-piano-a830.sh")
    for symbol in ("native_gop_handoff_call", "native_gop_handoff_memory", "native_gop_handoff_closed"):
        assert f"--externalize {symbol}" in build, f"PianoA830 would resolve its own weak {symbol}"
    print("GOP GPU wiring: startup, flip/copy ordering, retirement, teardown and externalization passed")


if __name__ == "__main__":
    main()
