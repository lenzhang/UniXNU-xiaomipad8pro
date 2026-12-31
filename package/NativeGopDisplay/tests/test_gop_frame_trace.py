#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay two outputs through the display's copy loop, the display holds and the GPU's fence; measure them with piano-bench.

The drivers' own code runs on one simulated clock (120 Hz, a tick is 1 us) and writes the timeline entries; piano-bench reads them back
as it reads the tablet's. The expected figures are worked out from the script's times below, not from the entries."""
from argparse import ArgumentParser
from pathlib import Path
import json
import os
import subprocess
import tempfile

from test_gop_vblank_dispatch import ROOT, TESTS, methods

DISPLAY = 'package/NativeGopDisplay/NativeGopDisplay.cpp'
N = 'bool __attribute__((noinline)) NativeGopDisplay::'
V = 'void __attribute__((noinline)) NativeGopDisplay::'
SOURCES = ['uint32_t traceID', 'uint8_t traceCursorOp', 'static gopdirect::Layout ioSurfaceLayout', 'static bool ioSurfaceLinear',
           'static bool ioSurfaceUbwcInitialized', 'static gopdirect::Surface ioSurfacePackedRgb', 'static gopbootcover::Picture bootPicture',
           'static PackedRows __attribute__((noinline)) readPackedRows', 'static OSObject *decodeFrame', 'template <class Read>\nstatic int readDecoded']
METHODS = [N + 'scaleCursor', N + 'compressedFlip', N + 'openDecoded', 'void NativeGopDisplay::dropDecoded', 'int NativeGopDisplay::saveBootArtwork',
           'int __attribute__((noinline)) NativeGopDisplay::saveStretched',
           'int NativeGopDisplay::decodeBootArtwork', 'IOMemoryDescriptor *NativeGopDisplay::fillFlip', 'IOMemoryDescriptor *NativeGopDisplay::fillCursorGlyph',
           'void NativeGopDisplay::recordCursor', 'void NativeGopDisplay::recordLatch', 'void NativeGopDisplay::traceFence', V + 'traceShown', V + 'traceVsync', 'void NativeGopDisplay::invalidateCursorHoldImage',
           N + 'runCursorPosition', V + 'prepareCursorRetry', 'bool NativeGopDisplay::cursorCanOutliveBase',
           'bool NativeGopDisplay::runCursorJob', 'void NativeGopDisplay::cursorRefusal', 'uint32_t NativeGopDisplay::callDirectFrame',
           N + 'restoreDirect', N + 'endDirectLease', N + 'keepDirect', N + 'releasePanelSurface', N + 'copyPanelPicture', V + 'clearScanout', 'bool NativeGopDisplay::panelFenceReady', 'void NativeGopDisplay::noteJobFence',
           'bool NativeGopDisplay::openSource', 'bool NativeGopDisplay::runJob', 'int NativeGopDisplay::copyBootArtwork', 'bool NativeGopDisplay::coverBootSwap',
           'bool NativeGopDisplay::directProducerReady', 'bool NativeGopDisplay::directSourcesCurrent',
           V + 'recordDirectLeaseFailure', 'gopfence::Acquire NativeGopDisplay::waitDirectFallback', N + 'runOrdinaryFallback', 'void NativeGopDisplay::leaveUndrawn', 'bool NativeGopDisplay::leaveDirectUndrawn',
           N + 'takeDirectLease', N + 'waitDirectLease', 'bool NativeGopDisplay::runDirectJob', N + 'planDirectShadow', N + 'composeDirect',
           'gopdirect::ShadowResult __attribute__((noinline)) NativeGopDisplay::redrawMovedCursor',
           'gopfence::WorkerAcquire __attribute__((noinline)) NativeGopDisplay::acquireWorkerFence',
           N + 'dpuFlip', N + 'callCursor', 'uint32_t __attribute__((noinline)) NativeGopDisplay::callDirect',
           V + 'traceFlip', V + 'traceCursor', V + 'traceDirect',
           V + 'traceRecord', V + 'traceBegin', 'void NativeGopDisplay::copyLoop']

MAIN = r'''
using namespace gopcompose;
struct Ring { std::vector<PianoTraceEntry> entries; } displayRing, gpuRing;
static void displaySink(uint64_t t, uint32_t kind, uint32_t a, uint32_t b, uint32_t c) { displayRing.entries.push_back({t ? t : clockUs, kind, a, b, c}); }
static void gpuSink(uint32_t kind, uint32_t a, uint32_t b, uint32_t c) { gpuRing.entries.push_back({clockUs, kind, a, b, c}); }

static std::vector<std::pair<uint64_t, uint32_t>> gpuDone;   // when the GPU finishes a job
static NativeGopDisplay *panel;
static uint64_t edges;
// What the GPU tells the display about its jobs: the newest issued and the newest done, from the last number before the replay's first.
static pianodisplay::Fence gpuState{2, 1ull << 63 | 0xfffffffdu, 0xfffffffdu, 0xfffffffdu, 0xfffffffdu};
void replayAdvance(uint64_t to)
{
  for (;;) {
    const uint64_t edge = (edges + 1) * kPeriodUs, gpu = gpuDone.empty() ? UINT64_MAX : gpuDone.front().first;
    const uint64_t next = std::min(edge, gpu);
    if (next > to) break;
    clockUs = std::max(clockUs, next);
    if (gpu <= edge) {
      const uint32_t fence = gpuDone.front().second;
      gpuDone.erase(gpuDone.begin());
      panel->producer.completed = gpuState.completed = fence;
      replayGpuRetire(fence);
    } else {
      ++edges;
      ++panel->fVblankIrqTicks;
      panel->fTimedVblankStamp = edge;
      panel->traceVsync();
    }
  }
  clockUs = std::max(clockUs, to);
}
static uint32_t surfaceFence;   // the picture's own fence where the swap told a later job's (0: it told this one)
uint32_t replayFence(const Job &job)
{
  const uint32_t wanted = job.fenced && surfaceFence ? surfaceFence : job.fence;
  for (const auto &[at, fence] : gpuDone)
    if (job.fenced && fence == wanted) {
      replayAdvance(std::min(at, clockUs + 5000));   // 5 ms: the wait's limit here
      break;
    }
  return wanted;
}
static void gpuSubmit(uint32_t fence, uint64_t done)
{
  panel->producer.issued = gpuState.issued = fence;
  replayGpuSubmit(fence);
  gpuDone.push_back({done, fence});
}
static void submit(uint32_t swap) { GOP_TRACE(true, kPianoTraceSwapSubmit, swap, replayHoldNewest(), 0); }

static std::vector<uint8_t> pixels(27983872);
static IOSurface page() { return {.width = 3200, .height = 2136, .rowBytes = 12800, .memory = {pixels.size(), pixels.data()}}; }
static IOSurface baseA = page(), baseB = page(), baseC = page(), baseD = page(), externalA = page(), externalB = page(), arrow;
static int32_t pointerX = 100;

// The gate programs a swap: its job goes to the copy loop.
static void program(NativeGopDisplay &d, uint32_t swap, Job job)
{
  job.serial = d.fWaitSerial = d.fDoneSerial + 1;
  job.fenced = job.fence != 0;
  job.flip = true;
  if (job.base) {
    job.scanoutFullscreen = job.scanoutFamilyReady = job.surfaceAcquire = true;
    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    job.scanout[0] = {d.producer, ioSurfaceMemory(base), base->seed};
    if (job.fence) job.scanout[0].producer.issued = surfaceFence ? surfaceFence : job.fence;
  }
  if (job.overlay) {
    job.x1 = pointerX;
    job.y1 = 50;
    job.scanout[1] = {d.producer, ioSurfaceMemory(&arrow), arrow.seed};
  }
  job.scanoutActive = job.overlay ? 3 : 1;
  d.fCopyRequestTime = clockUs;
  if (!job.refresh) GOP_TRACE(d.tracedPanel(), kPianoTraceSwapProgram, swap, job.fence, uint32_t(job.serial));
  if (swap) d.scratch.flight.push(nullptr, swap, job.serial, clockUs, job.onlyCursorPosition(), {}, d.fDoneSerial);
  Job displaced;
  assert(offer(d.fSlot, job, &displaced) == Offer::Taken);
}
static Job frame(const IOSurface &base, uint32_t fence, bool pointerChanged)
{
  Job job{};
  job.kind = Job::kFull;
  job.base = &base;
  job.fence = fence;
  job.scanoutChanged = pointerChanged ? 3 : 1;
  job.overlayChanged = pointerChanged;
  if (panel->scene > 1) job.overlay = &arrow;   // from the second frame on
  return job;
}
static void movePointer(NativeGopDisplay &d, uint32_t swap)
{
  pointerX += 7;
  Job job{};
  job.kind = Job::kCursor;
  job.overlay = &arrow;
  job.overlayChanged = job.cursorPositionOnly = true;
  job.scanoutChanged = 2;
  submit(swap);
  program(d, swap, job);
}

static void run(NativeGopDisplay &d)
{
  auto *before = replaying;
  replaying = &d;
  d.copyLoop();
  replaying = before;
}
// The second output: two frames, copied, in the panel's second frame. Neither is the panel's.
static void externalOutput()
{
  static NativeGopDisplay d;
  d.fExternal = true;
  d.dpu.refuseFlips = true;
  d.script = {[](NativeGopDisplay &d) { program(d, 71, [] { Job j = frame(externalA, 0, false); j.overlay = nullptr; return j; }()); },
              [](NativeGopDisplay &d) { program(d, 72, [] { Job j = frame(externalB, 0, false); j.overlay = nullptr; return j; }()); }};
  run(d);
  assert(d.properties["frames-shown"] == 2 && d.properties["frames-copied"] == 2 && !d.properties.count("pointer-updates"));
}

static const std::vector<void (*)(NativeGopDisplay &)> script = {
  // Frame 1, on its own hold; the last fence but one before the rollover. No lease yet: the swap tells the newest job, another program's,
  // and the display learns the picture's own fence as it waits.
  [](NativeGopDisplay &d) {
    d.fDirectEnabled = false;
    replayAdvance(1000);
    const auto hold = replayHoldTake();
    replayAdvance(1500);
    submit(1);
    replayAdvance(2000);
    gpuSubmit(0xfffffffeu, 6000);
    gpuSubmit(0xffffffffu, 10500);
    replayAdvance(2200);
    replayHoldEnd(hold);
    replayAdvance(6100);
    surfaceFence = 0xfffffffeu;
    program(d, 1, frame(baseA, 0xffffffffu, false));
  },
  [](NativeGopDisplay &d) {   // frame 2 with the pointer: its swap waits for its own hold and an earlier one that ends later
    d.fDirectEnabled = true;
    surfaceFence = 0;
    replayAdvance(8500);
    const auto earlier = replayHoldTake();
    replayAdvance(8600);
    const auto own = replayHoldTake();
    replayAdvance(8700);
    submit(2);
    replayAdvance(8750);
    externalOutput();
    replayAdvance(11000);
    replayHoldEnd(own);
    replayAdvance(11200);
    gpuSubmit(1, 14000);      // the ring's numbers skip 0
    replayAdvance(12000);
    replayHoldEnd(earlier);
    replayAdvance(12100);
    program(d, 2, frame(baseB, 1, true));
  },
  [](NativeGopDisplay &d) { replayAdvance(17000); movePointer(d, 3); },   // the pointer alone
  [](NativeGopDisplay &d) { replayAdvance(25100); movePointer(d, 4); },   // a pen hovers, a position a refresh
  [](NativeGopDisplay &d) { replayAdvance(33400); movePointer(d, 5); },
  [](NativeGopDisplay &d) { replayAdvance(41800); movePointer(d, 6); },
  [](NativeGopDisplay &d) {   // a refresh shows what is there: nothing new
    replayAdvance(42500);
    Job job = frame(baseB, 0, false);
    job.refresh = true;
    program(d, 0, job);
  },
  [](NativeGopDisplay &d) {   // frame 3: the lease is refused, so it goes through the shadow copy
    d.gpu.failPlatform = true;
    replayAdvance(49000);
    submit(7);
    gpuSubmit(2, 50000);
    replayAdvance(50100);
    program(d, 7, frame(baseC, 2, false));
  },
  [](NativeGopDisplay &d) {   // frame 4: the GPU is late, so its own job draws nothing
    d.ordinaryReady = false;
    replayAdvance(59000);
    submit(8);
    gpuSubmit(3, 75000);
    replayAdvance(59500);
    program(d, 8, frame(baseD, 3, false));
  },
  [](NativeGopDisplay &d) {   // and a later refresh shows it, once
    assert(d.fUnfinished);
    d.ordinaryReady = true;
    replayAdvance(76000);
    d.fRefreshPolicy = kRefreshAlways;
    Job job = frame(baseD, 0, false);
    job.refresh = job.last = true;
    program(d, 0, job);
  },
  [](NativeGopDisplay &d) {
    Job job = frame(baseD, 0, false);
    job.refresh = job.last = true;
    program(d, 0, job);
  },
};

static void write(const char *path, const Ring &ring)
{
  PianoTraceHeader h{PIANO_TRACE_MAGIC, PIANO_TRACE_VERSION, sizeof(PianoTraceEntry), 256, 0, 1000, 1, 0, ring.entries.size(), clockUs};
  std::vector<PianoTraceEntry> slots = ring.entries;
  assert(slots.size() <= h.capacity);
  slots.resize(h.capacity);
  FILE *f = std::fopen(path, "wb");
  assert(f && std::fwrite(&h, sizeof h, 1, f) == 1 && std::fwrite(slots.data(), sizeof slots[0], slots.size(), f) == slots.size());
  std::fclose(f);
}

int main(int, char **argv)
{
  static NativeGopDisplay d;
  panel = &d;
  d.fDirectEnabled = true;
  d.producer = gpuState;
  d.script = script;
  clockUs = 0;
  goptrace::sink = displaySink;
  replayHoldStart(displaySink);
  replayGpuStart(0xfffffffdu, gpuSink);
  run(d);
  write(argv[1], gpuRing);
  write(argv[2], displayRing);
  for (const auto &[name, value] : d.properties) std::printf("%s=%llu\n", name.c_str(), static_cast<unsigned long long>(value));
}
'''


def build(command):
    subprocess.run([str(word) for word in command], check=True)


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--driver', type=Path, help='read NativeGopDisplay.cpp from this file')
    parser.add_argument('--keep', type=Path, help='leave the two rings in this directory')
    args = parser.parse_args()
    cxx = os.environ.get('CXX', 'c++')
    checks = ['-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-pthread']
    a830 = ROOT / 'package/PianoA830/adreno830'
    bodies = '\n'.join(methods(args.driver or DISPLAY, SOURCES + METHODS, None))
    driver = (ROOT / (args.driver or DISPLAY)).read_text()
    bodies = driver[driver.index('struct PackedRows {'):].split('\n};', 1)[0] + '\n};\n' + bodies
    bodies = bodies.replace('__asm__ volatile("dsb sy" ::: "memory");', 'std::atomic_thread_fence(std::memory_order_seq_cst);')
    with tempfile.TemporaryDirectory() as temp:
        temp = Path(temp)
        source = temp / 'frame_replay.cpp'
        source.write_text('#define GOP_FRAME_REPLAY 1\n#include <vector>\n#include "../GopFlipTrace.h"\n#include "../GopInFlight.h"\n#include "../GopPanelPower.h"\n'
                          '#include "cursor_path_fixture.h"\n' + bodies + MAIN)
        library = ['-dynamiclib', '-fvisibility=hidden']
        jobs = [
            [cxx, '-std=c++20', *checks, *library, '-I', TESTS, TESTS / 'frame_replay_hold.cpp', '-o', temp / 'libhold.dylib'],
            [cxx, '-std=c++23', *checks, *library, '-DADRENO830_HOST_TEST', '-DADRENO830_MACOS', '-I', a830 / 'tests', '-I', a830,
             '-I', ROOT / 'package/include', '-I', ROOT / 'package/PianoPower', '-I', ROOT / 'package/PianoA830/kits/AdrenoPM4',
             '-I', ROOT / 'package/PianoA830/kits/ArmSmmu4K', TESTS / 'frame_replay_gpu.cpp',
             a830 / 'A830Fence.cpp', a830 / 'A830Irq.cpp', a830 / 'Adreno830Status.cpp', '-o', temp / 'libgpu.dylib'],
            [cxx, '-std=c++20', *checks, '-Wno-unused-function', '-DPIANO_GOP_IOSURFACE_LAYOUT=1', '-I', TESTS, '-c', source, '-o', temp / 'replay.o'],
            [os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'package/include',
             ROOT / 'tooling/benchmarks/piano-bench.c', '-framework', 'IOKit', '-framework', 'CoreFoundation',
             '-framework', 'CoreGraphics', '-o', temp / 'piano-bench'],
        ]
        running = [subprocess.Popen([str(word) for word in job]) for job in jobs]
        if any([job.wait() for job in running]):
            raise SystemExit(1)
        build([cxx, *checks, temp / 'replay.o', temp / 'libhold.dylib', temp / 'libgpu.dylib', '-o', temp / 'replay'])
        rings = [(args.keep or temp) / 'gpu.bin', (args.keep or temp) / 'display.bin']
        out = subprocess.run([str(temp / 'replay'), *map(str, rings)], check=True, text=True, stdout=subprocess.PIPE).stdout
        counts = dict(line.split('=') for line in out.splitlines())
        summary = json.loads(subprocess.run([str(temp / 'piano-bench'), 'trace', 'analyze', *map(str, rings), '120'], check=True,
                                            text=True, stdout=subprocess.PIPE).stdout)

    def figures(name, *expected):
        got, expected = summary[name], sorted(expected)
        want = {'n': len(expected), 'min': expected[0], 'max': expected[-1], 'mean': sum(expected) / len(expected)}
        assert all(abs(got[k] - v) < 0.0015 for k, v in want.items()), (name, got, want)

    # Edges are 8.333 ms apart and a call returns 0.020 ms after the one that latched it: frame 1 at the first, 2 at the second, 3 at the
    # seventh. A fence check takes 0.010 ms. Frame 4's own job drew nothing; the refresh at 76.000 ms copied it in 0.900 ms.
    shown = [8.353, 16.686, 58.351, 76.910]
    assert (summary['shown_frames'], summary['flipped_frames'], summary['copied_frames']) == (4, 3, 1), summary
    figures('frame_ms', *(b - a for a, b in zip(shown, shown[1:])))
    figures('submit_to_shown_ms', shown[0] - 1.5, shown[1] - 8.7, shown[2] - 49, shown[3] - 59)
    figures('hold_ms', 2.2 - 1.5, 12 - 8.7)          # swap 2's own hold ended at 11.0, the earlier one at 12.0
    figures('gpu_render_ms', 4, 14 - 11.2, 1, 16)    # fence 1 follows 0xffffffff
    # Frame 1 waits for the picture's own fence, done already; 2 until 14.000 ms; 3's lease has the answer at once; 4 gives up after 5 ms.
    figures('fence_wait_ms', 0.010, 1.910, 0, 5.010)
    figures('dpu_latch_us', 8353 - 6110, 16686 - 14010, 58351 - 50110, 66684 - 64510)   # 4 puts a copy of the last frame there
    # Swap 2 changed the pointer with its frame; four moves of the pointer alone, none of them a frame.
    assert summary['pointer_updates'] == 5 and summary['held_swaps'] == 2 and summary['gpu_retire_irq'] == 5, summary
    figures('pointer_ms', 17.010 - shown[1], 25.110 - 17.010, 33.410 - 25.110, 41.810 - 33.410)
    assert counts == {'frames-shown': '4', 'frames-flipped': '3', 'frames-copied': '1', 'pointer-updates': '5'}, counts
    print('GOP frame timeline: 4 frames of the panel and 2 of the external output counted once each, 5 pointer updates apart; '
          "a swap's wait for an earlier hold, the GPU's fences over the rollover, per-frame latencies as scripted")


if __name__ == '__main__':
    raise SystemExit(main())
