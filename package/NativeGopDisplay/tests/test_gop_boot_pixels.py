#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Once WindowServer has shown a frame, the picture of the start is never on the panel again (W-452).

Runs the production copy loop and looks at the pixels the panel scans after each step: a refresh-rate change, a lease lost while
nothing is drawn, a frame the GPU has not finished, the display going off, a revert of PianoDpu's own. A GPU that is busy never makes the
panel black (W-568).
--driver runs the same steps on another NativeGopDisplay.cpp."""

from argparse import ArgumentParser
from pathlib import Path
import os
import subprocess
import tempfile

from test_gop_frame_trace import DISPLAY, MAIN, METHODS, SOURCES
from test_gop_vblank_dispatch import ROOT, TESTS, methods

STEPS = MAIN[:MAIN.index('// The second output: two frames')] + r'''
// No GPU and no display holds of their own here.
void replayHoldStart(ReplaySink) {}
uint32_t replayHoldNewest() { return 0; }
void replayGpuSubmit(uint32_t) {}
void replayGpuRetire(uint32_t) {}

constexpr uint32_t kBoot = 0xff777777, kCleared = 0, kA = 0xff0000aa, kB = 0xff00bb00;
constexpr size_t kPixels = size_t(3200) * 2136;
static std::vector<uint32_t> splash(kPixels), imageA(kPixels, kA), imageB(kPixels, kB), logo(kPixels), tiles;
static IOSurface picture(std::vector<uint32_t> &image)
{
  return {.width = 3200, .height = 2136, .rowBytes = 12800, .memory = {image.size() * 4, reinterpret_cast<const uint8_t *>(image.data())}};
}
static IOSurface a, b, artwork;
// The same picture as WindowServer's own desktop: compressed tiles of the native size.
static void compress(IOSurface &surface, std::vector<uint32_t> &image)
{
  tiles.assign(27983872 / 4, image[0]);
  surface = {.format = gopcompose::kFormatBGRALossless, .width = 3200, .height = 2136, .rowBytes = 12800,
             .memory = {tiles.size() * 4, reinterpret_cast<const uint8_t *>(tiles.data())}, .planes = 1, .compression = 2,
             .plane = {3200, 2136, 0, 12800, 4}};
}
static uint32_t fences;

// What the panel shows, one colour over all of it.
static uint32_t onPanel(const NativeGopDisplay &d)
{
  const auto *surface = static_cast<const IOSurface *>(d.dpu.base);
  const auto &image = !surface ? splash : surface == &a ? imageA : surface == &b ? imageB : logo;
  if (surface != &artwork) assert(std::all_of(image.begin(), image.end(), [&](uint32_t p) { return p == image[0]; }));
  return image[0];
}
static bool splashIs(uint32_t colour) { return std::all_of(splash.begin(), splash.end(), [&](uint32_t p) { return p == colour; }); }
static void show(NativeGopDisplay &d, const IOSurface &base, uint64_t after = 0)
{
  replayAdvance(clockUs + 1000);
  submit(++fences);
  gpuSubmit(fences, clockUs + after);
  replayAdvance(clockUs + 1);
  Job job = frame(base, fences, false);
  job.overlay = nullptr;
  program(d, fences, job);
}
static void park(NativeGopDisplay &d, bool dark)
{
  d.fDirectBarrier = true;
  d.fDirectBarrierDone = false;
  d.fDirectBarrierDark = dark;
}
static void step(const char *name, std::vector<void (*)(NativeGopDisplay &)> script, bool cover = false)
{
  NativeGopDisplay d;
  panel = &d;
  std::fill(splash.begin(), splash.end(), kBoot);
  a = picture(imageA);
  b = picture(imageB);
  artwork = picture(logo);
  gpuDone.clear();
  d.fScanout = reinterpret_cast<uint8_t *>(splash.data());
  d.fDirectEnabled = true;
  d.scratch.bootCover.enabled = cover;
  d.producer = gpuState = {2, 1ull << 63, fences, fences, fences};
  d.script = script;
  run(d);
  assert(d.scene == script.size());
  std::printf("  %s\n", name);
}

int main()
{
  for (uint32_t y = 2136 / 2 - 64; y < 2136 / 2 + 64; ++y)
    std::fill_n(logo.data() + y * 3200 + 3200 / 2 - 64, 128, 0xfff0f0f0u);
  goptrace::sink = [](uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) {};

  goptiles::desktop.want(true);
  goptiles::desktop.connected(1);
  static bool leased;

  step("refresh-rate change: the frame stays, its lease ends, the next frame is direct again", {
    [](NativeGopDisplay &d) { assert(onPanel(d) == kBoot); show(d, a); },
    [](NativeGopDisplay &d) {
      assert(onPanel(d) == kA && a.lease.refs);
      park(d, false);
    },
    [](NativeGopDisplay &d) {
      assert(d.fDirectBarrierDone && d.fDirectBarrierOK && !a.lease.refs && !d.fDirectNeedsShadow);
      assert(onPanel(d) == kA && "the last frame stays through the mode change");
      d.fDirectBarrier = false;
      show(d, b);
    },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kB && b.lease.refs && d.dpu.directFrames == 2); }});

  step("refresh-rate change, then the same surface drawn again", {
    [](NativeGopDisplay &d) { show(d, a); },
    [](NativeGopDisplay &d) { park(d, false); },
    [](NativeGopDisplay &d) {
      assert(d.dpu.base == &a && !a.lease.refs && !d.dpu.scanoutReads && "the frame itself, no copy");
      d.fDirectBarrier = false; ++a.seed; show(d, a);
    },
    [](NativeGopDisplay &d) {
      assert(onPanel(d) == kA && !a.lease.refs && !d.fUnfinished && d.dpu.directFrames == 1);
      show(d, b);
    },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kB && b.lease.refs && d.dpu.directFrames == 2); }});

  // The copy of a compressed frame needs the GPU client. It did not answer in time at 7 of 13 changes (tablet 1, W-457).
  step("refresh-rate change of a compressed frame while no GPU client answers", {
    [](NativeGopDisplay &d) { compress(a, imageA); show(d, a); },
    [](NativeGopDisplay &d) { assert(d.dpu.scanned.plane.modifier && !gGpu.rows); park(d, false); },
    [](NativeGopDisplay &d) {
      assert(onPanel(d) == kA && "the last frame stays, never black");
      assert(d.fDirectBarrierOK && !a.lease.refs && !gGpu.offers);
      d.fDirectBarrier = false;
      show(d, b);
    },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kB); }});

  step("the surface on the panel drawn again under its lease", {
    [](NativeGopDisplay &d) { show(d, a); },
    [](NativeGopDisplay &d) { ++a.seed; show(d, a); },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kA && !a.lease.refs && !d.fUnfinished && splashIs(kCleared)); }});

  // The flip trace names it: the jobs that wrote a surface after the fence its frame was judged finished by (W-457).
  for (const bool direct : {true, false}) {
    const uint64_t before = gFlipTrace->counts[unsigned(gopcompose::fliptrace::Count::written)];
    leased = direct;
    step(direct ? "a surface written while it is on the panel, a direct frame" : "a surface written while it is on the panel, a flip", {
      [](NativeGopDisplay &d) { d.fDirectEnabled = leased; show(d, a); },
      [](NativeGopDisplay &d) { d.writers.push_back({d.surfacePage(&a), fences + 7}); show(d, b); },
      [](NativeGopDisplay &d) { d.writers.push_back({d.surfacePage(&a), fences + 90}); d.writers.push_back({d.surfacePage(&b), fences}); show(d, a); },
      [](NativeGopDisplay &) {
        using namespace gopcompose::fliptrace;
        const uint64_t n = gFlipTrace->total;
        const auto last = [&](uint64_t back) -> const Entry & { return gFlipTrace->slots[(n - back) & (kCapacity - 1)]; };
        assert(last(3).fence == fences - 2 && last(3).wrote == 0 && last(3).wroteEnd == fences - 2 + 7);
        assert(last(2).fence == fences - 1 && last(2).wrote == 0 && last(2).wroteEnd == fences - 1);
        assert(last(1).fence == fences && last(1).wrote == fences - 1 + 90 && !last(1).wroteEnd);
      }});
    assert(gFlipTrace->counts[unsigned(gopcompose::fliptrace::Count::written)] == before + 2);
  }

  step("the lease ends while nothing is drawn", {
    [](NativeGopDisplay &d) { show(d, a); },
    [](NativeGopDisplay &d) { d.gpu.leaseValid = false; d.timeOut = true; },
    [](NativeGopDisplay &d) { assert(!a.lease.refs && onPanel(d) == kA); }});

  step("a frame the GPU has not finished: a copy of the last one, then the frame", {
    [](NativeGopDisplay &d) { show(d, a); },
    [](NativeGopDisplay &d) { d.ordinaryReady = false; show(d, b, 50000); },
    [](NativeGopDisplay &d) {
      assert(d.fUnfinished && !a.lease.refs && !d.dpu.base && "the swap is over: its producer may draw the old surface again");
      assert(onPanel(d) == kA && "a copy of the last frame");
      d.ordinaryReady = true;
      show(d, b);
    },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kB); }});

  step("the same without direct scanout", {
    [](NativeGopDisplay &d) { d.fDirectEnabled = false; show(d, a); },
    [](NativeGopDisplay &d) { assert(d.dpu.base == &a); d.ordinaryReady = false; show(d, b, 50000); },
    [](NativeGopDisplay &d) { assert(d.fUnfinished && !d.dpu.base && onPanel(d) == kA); }});

  // The GPU is busy with a long job: it neither finishes the next frame nor decodes the last one's tiles (tablet 1, W-568).
  static IOSurface rows;
  rows = picture(imageA);
  static const auto held = [](NativeGopDisplay &d) {
    return onPanel(d) == kA && d.dpu.base == &a && !a.lease.refs && !d.scratch.flight.empty() && d.fDoneSerial < d.fWaitSerial &&
           !d.fUnfinished;
  };
  for (const bool direct : {true, false}) {
    leased = direct;
    step(direct ? "the GPU is busy: the last frame stays until the next one is done" : "the same without direct scanout", {
      [](NativeGopDisplay &d) { d.fDirectEnabled = leased; compress(a, imageA); show(d, a); },
      [](NativeGopDisplay &d) { assert(onPanel(d) == kA); d.ordinaryReady = false; show(d, b, 50000); },
      [](NativeGopDisplay &d) { assert(held(d) && "never black, and its producer does not get the surface back"); },
      [](NativeGopDisplay &d) { assert(held(d)); d.ordinaryReady = true; },
      [](NativeGopDisplay &d) { assert(onPanel(d) == kB && d.fDoneSerial == d.fWaitSerial && !d.fUnfinished && !d.fUnfinishedJobs); }});
  }

  step("the GPU is busy and the next frame was written again: the last one stays until it can be copied", {
    [](NativeGopDisplay &d) { compress(a, imageA); show(d, a); },
    [](NativeGopDisplay &d) { show(d, b); ++b.seed; },
    [](NativeGopDisplay &d) { assert(held(d)); },
    [](NativeGopDisplay &d) { assert(held(d)); gGpu.rows = &rows; },
    [](NativeGopDisplay &d) {
      assert(onPanel(d) == kA && !d.dpu.base && d.fUnfinished && d.fDoneSerial == d.fWaitSerial);
      gGpu.rows = nullptr;
      show(d, b);
    },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kB); }});

  step("the display goes off while the GPU is busy: black at once, then the next frame", {
    [](NativeGopDisplay &d) { compress(a, imageA); show(d, a); },
    [](NativeGopDisplay &d) { d.ordinaryReady = false; show(d, b, 50000); },
    [](NativeGopDisplay &d) { assert(held(d)); park(d, true); },
    [](NativeGopDisplay &d) {
      assert(d.fDirectBarrierOK && !d.dpu.base && onPanel(d) == kCleared);
      d.fDirectBarrier = false;
      d.ordinaryReady = true;
    },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kB); }});

  step("WindowServer ends while the GPU is busy: its swap is over, the frame stays until the next WindowServer's", {
    [](NativeGopDisplay &d) { compress(a, imageA); show(d, a); },
    [](NativeGopDisplay &d) { d.ordinaryReady = false; show(d, b, 50000); },
    [](NativeGopDisplay &d) { assert(held(d)); d.fDirectClosedThrough = d.fWaitSerial; },
    [](NativeGopDisplay &d) {
      assert(onPanel(d) == kA && d.fDoneSerial == d.fWaitSerial);
      d.ordinaryReady = true;
      show(d, b);
    },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kB && d.dpu.base == &b); }});

  step("the display goes off, from a direct frame and from a kept one: black", {
    [](NativeGopDisplay &d) { show(d, a); },
    [](NativeGopDisplay &d) { park(d, true); },
    [](NativeGopDisplay &d) {
      assert(d.fDirectBarrierOK && !a.lease.refs && !d.dpu.base && onPanel(d) == kCleared);
      d.fDirectBarrier = false;
      show(d, b);
    },
    [](NativeGopDisplay &d) { park(d, false); },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kB); park(d, true); },
    [](NativeGopDisplay &d) { assert(d.fDirectBarrierOK && !d.dpu.base && onPanel(d) == kCleared); }});

  step("PianoDpu goes back to the boot framebuffer by itself: black", {
    [](NativeGopDisplay &d) { show(d, a); },
    [](NativeGopDisplay &d) { d.dpu.base = nullptr; assert(onPanel(d) == kCleared); }});

  step("the start: its picture stays until WindowServer's first scene is on the panel", {
    [](NativeGopDisplay &d) { assert(onPanel(d) == kBoot); show(d, artwork); },
    [](NativeGopDisplay &d) { assert(d.dpu.base == &artwork && d.scratch.bootCover.enabled && splashIs(kBoot)); show(d, a); },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kA && !d.scratch.bootCover.enabled && splashIs(kCleared)); }}, true);

  step("the start: WindowServer switches the display off before its first frame, the picture of the start stays", {
    [](NativeGopDisplay &d) { park(d, true); },
    [](NativeGopDisplay &d) {
      assert(d.fDirectBarrierDone && d.fDirectBarrierOK && !d.dpu.base && onPanel(d) == kBoot);
      d.fDirectBarrier = false;
      show(d, artwork);
    },
    [](NativeGopDisplay &d) { assert(d.dpu.base == &artwork && splashIs(kBoot)); show(d, a); },
    [](NativeGopDisplay &d) { assert(onPanel(d) == kA && splashIs(kCleared)); }}, true);

  std::puts("NativeGopDisplay boot pixels: 18 scenarios passed");
}
'''


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--driver', type=Path, help='read NativeGopDisplay.cpp from this file')
    args = parser.parse_args()
    driver = (ROOT / (args.driver or DISPLAY)).read_text()
    names = [m for m in SOURCES + METHODS if '\n' + m in driver or driver.startswith(m)] if args.driver else SOURCES + METHODS
    bodies = '\n'.join(methods(args.driver or DISPLAY, names, None))
    bodies = driver[driver.index('struct PackedRows {'):].split('\n};', 1)[0] + '\n};\n' + bodies
    bodies = bodies.replace('__asm__ volatile("dsb sy" ::: "memory");', 'std::atomic_thread_fence(std::memory_order_seq_cst);')
    with tempfile.TemporaryDirectory() as temp:
        source, binary = Path(temp) / 'boot_pixels.cpp', Path(temp) / 'boot_pixels'
        source.write_text('#define GOP_FRAME_REPLAY 1\n#include <algorithm>\n#include <vector>\n#include "../GopFlipTrace.h"\n#include "../GopInFlight.h"\n'
                          '#include "../GopPanelPower.h"\n#include "cursor_path_fixture.h"\n' + bodies + STEPS)
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-DPIANO_GOP_IOSURFACE_LAYOUT=1',
                        '-I', str(TESTS), str(source), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
