#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The physical display's own path on host doubles: head, vsync, frames, cursor, sleep, unplug. GOP_DRIVER names another driver text."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = Path(os.environ.get('GOP_DRIVER', tests.parent / 'NativeGopDisplay.cpp')).read_text()


def body(start):
    at = driver.index(start)
    return driver[at:driver.index('\n}', at) + 3]


def cut(text, end, rest):
    return text[:text.index(end)] + rest


whole = ['static gopdirect::Layout ioSurfaceLayout(', 'static bool ioSurfaceUbwcInitialized(',
         'static gopdirect::Surface ioSurfacePackedRgb(',
         'IOReturn NativeGopDisplay::queryDpHead(', 'void NativeGopDisplay::finishWaitingSwap(', 'bool NativeGopDisplay::clearDpFrames(',
         'bool NativeGopDisplay::removeDpHead(', 'void NativeGopDisplay::setDpGeometry(', 'bool NativeGopDisplay::installDpHead(',
         'void NativeGopDisplay::dpHeadChanged(', 'bool NativeGopDisplay::pollDpHead(', 'bool NativeGopDisplay::tickDp_gated(',
         'IOService *NativeGopDisplay::dpPort(', 'static __attribute__((noinline)) IOMemoryDescriptor *fillExternal(',
         'static __attribute__((noinline)) IOMemoryDescriptor *fillExternalCursor(', 'void NativeGopDisplay::powerDp(',
         'IOReturn NativeGopDisplay::setDpMode(', 'IOReturn NativeGopDisplay::refuseDpMode(', 'bool NativeGopDisplay::runDpJob(',
         'bool NativeGopDisplay::vblankArm(', 'void NativeGopDisplay::vblFired(', 'void NativeGopDisplay::retainJob(',
         'void NativeGopDisplay::releaseJob(', 'void NativeGopDisplay::queueRefresh(', 'void NativeGopDisplay::queueRetry(', 'void NativeGopDisplay::noteJobFence(',
         'bool NativeGopDisplay::panelFenceReady(', 'void NativeGopDisplay::recordLatch(', 'uint64_t NativeGopDisplay::shownPeriodNs(',
         'void NativeGopDisplay::stageFrameInfo_gated(']
parts = [body(start) for start in whole]
# The physical display's share of the functions that serve every display.
parts.append(cut(body('void NativeGopDisplay::vblankTick('), '    if (!presentationOnline())', '}\n'))
begin = body('IOReturn NativeGopDisplay::swap_begin_gated()\n')
tail = '    if (fPhysical) {\n        tickDp_gated(false);\n        return kIOReturnSuccess;\n    }\n'
assert begin.index('    // A thumbnail that is due') < begin.index(tail) < begin.index('    // D6: no tick while')
parts.append(cut(begin, '    // A thumbnail that is due', tail + '    return kIOReturnSuccess;\n}\n').replace(
    'const auto [pacedWake, waitingForTime, waitingForHold] = ', ''))
done = body('void NativeGopDisplay::jobDoneAction(')
at = done.index('    if (display->fPhysical) {')
parts.append('void NativeGopDisplay::jobDonePhysical(NativeGopDisplay *display)\n{\n'
             '    const bool done = true;\n'
             '    IOMFBSwapIORequest *swap = display->fWaitingSwap;\n'
             '    const auto drawSkipped = [] {};\n' + done[at:done.index('\n    }\n', at) + 7] + '}\n')
# What the worker and the power path hand these functions.
loop = driver.split('void NativeGopDisplay::copyLoop()', 1)[1]
assert 'flipped = runDpJob(job, retired, covered);' in loop
assert 'if (fPhysical && wakeSwap)\n            fSwapTimeline->dpLatch = flipped ? fFrameInfoFlipTime : 0;' in loop
power = body('IOReturn NativeGopDisplay::do_power_state_change_gated(')
assert power.index('if (on == fDisplayOn)') < power.index('if (fPhysical)\n        powerDp(on);') < power.index('__atomic_store_n(&fDisplayOn, on')

assert 'if (!goprefresh::setsGpuClock(lit, fExternal) || __atomic_exchange_n(&gFrameTimed, true' in driver   # and not the panel's frames alone

main = r'''
using gopcompose::SwapLayers;
constexpr pianodp::DpExternalTiming kUhd{{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 594000000, 60u << 16};
constexpr pianodp::DpExternalTiming kHd{{2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true}, 148500000, 60u << 16};

struct Rig {
  NativeGopDisplay d;
  IOSurface a{3840, 2160}, b{3840, 2160}, c{3840, 2160}, arrow{64, 64};
  std::vector<std::unique_ptr<IOMFBSwapIORequest>> swaps;
  explicit Rig(bool connected = true)
  {
    gDisplay = &d;
    arrow.glyph[2] = 20;
    arrow.glyph[3] = 24;
    d.timer.ms = 1;
    if (connected) connect();
  }
  ~Rig()
  {
    d.dpu.gone();
    d.headEvent();
    d.settle();
    d.headEvent();
    CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1 && arrow.refs == 1 && a.memory.refs == 1 && b.memory.refs == 1 && arrow.memory.refs == 1);
    CHECK(d.completed.size() + d.dropped.size() == swaps.size() && !d.lock.held);
  }
  void announce(uint64_t generation, const pianodp::DpExternalTiming &mode = kUhd, uint32_t id = 100, uint16_t product = 7)
  {
    d.dpu.head = {.generation = generation, .sink = {.manufacturer = 0x4c2d, .product = product, .widthMm = 600, .heightMm = 340},
                  .mode = mode, .timingId = id};
    d.dpu.modes = {{mode, id}};
  }
  void connect() { announce(1); d.headEvent(); REQUIRE(d.fPlugged && d.dpGeneration() == 1); }
  IOMFBSwapIORequest &swap(const SwapLayers &layers, uint32_t fence = 0, bool ready = true)
  {
    swaps.push_back(std::make_unique<IOMFBSwapIORequest>());
    auto &s = *swaps.back();
    s.layers = layers;
    s.fence = fence;
    s.ready = ready;
    s.id = uint32_t(swaps.size());
    d.submit(s);
    return s;
  }
  IOMFBSwapIORequest &show(IOSurface &s, uint32_t fence = 0, bool ready = true) { return swap({.mask = 1, .surface = {&s}}, fence, ready); }
  IOMFBSwapIORequest &cursor(IOSurface *s, int x, int y) { return swap({.mask = 2, .surface = {nullptr, s}, .x1 = x, .y1 = y}); }
};

// WindowServer's surfaces themselves are flipped, as soon as submitted; the swap completes when its frame is on the output.
static void frames()
{
  Rig r;
  CHECK(r.d.plugs == std::vector<unsigned>{1} && r.d.fVideo.v_width == 3840 && r.d.fRefreshHz == 60 && r.d.state.dpModes.count == 1);
  auto &first = r.show(r.a);
  CHECK(r.d.fSlot.busy && r.d.completed.empty());        // no wait for a vsync
  r.show(r.b);
  CHECK(r.d.dpu.latched.empty());
  r.d.settle();
  CHECK(r.d.dpu.latched == (std::vector<const void *>{&r.a, &r.b}) && r.d.completed.size() == 2 && r.d.completed[0] == &first);
  CHECK(r.d.fFlips == 2 && !r.d.fUnfinished && r.d.dropped.empty());
  // Black is WindowServer's too.
  r.swap({.mask = 1});
  r.d.settle();
  CHECK(!r.d.dpu.picture && r.d.dpu.latched.size() == 3 && !r.d.fUnfinished);
}

// The cursor has a plane of its own: a move leaves the picture alone, off the screen it is hidden, a refused one is offered again.
static void cursorPlane()
{
  Rig r;
  r.show(r.a);
  r.d.settle();
  const size_t base = r.d.dpu.latched.size();
  for (int i = 0; i < 20; ++i) {
    r.cursor(&r.arrow, 100 + i, 50);
    r.d.settle();
    CHECK(r.d.dpu.glyph == &r.arrow && r.d.dpu.x == 100 + i && r.d.dpu.frames.back().keepBase);
  }
  CHECK(r.d.dpu.latched.size() == base && r.d.dpu.picture == &r.a);
  r.cursor(&r.arrow, 5000, 50);
  r.d.settle();
  CHECK(!r.d.dpu.glyph && r.d.dpu.picture == &r.a);
  r.cursor(&r.arrow, -4, -4);   // partly
  r.d.settle();
  CHECK(r.d.dpu.glyph == &r.arrow && r.d.dpu.x == -4);
  r.cursor(nullptr, 0, 0);
  r.d.settle();
  CHECK(!r.d.dpu.glyph);
  // A picture that comes with its cursor is one request.
  const size_t requests = r.d.dpu.frames.size();
  r.swap({.mask = 3, .surface = {&r.b, &r.arrow}, .x1 = 7, .y1 = 8});
  r.d.settle();
  CHECK(r.d.dpu.frames.size() == requests + 1 && r.d.dpu.picture == &r.b && r.d.dpu.glyph == &r.arrow);
}

// A frame the output refuses, or whose GPU work is not done, is offered again as its swap completes and then at every vsync; the swap is not
// held and the frame before stays.
static void retries()
{
  Rig r;
  r.show(r.a);
  r.d.settle();
  r.d.dpu.refuseFrames = 3;
  r.show(r.b);
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.a && r.d.fUnfinished && r.d.completed.size() == 2 && r.d.dpu.armed);
  r.d.frame();
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.a && r.d.fUnfinished);
  r.d.frame();
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.b && !r.d.fUnfinished && r.d.fRetries >= 2);

  // A cursor swap that comes first brings the owed picture along.
  r.d.dpu.refuseFrames = 2;
  r.show(r.a);
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.b && r.d.fUnfinished);
  r.cursor(&r.arrow, 1, 1);
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.a && r.d.dpu.glyph == &r.arrow && !r.d.fUnfinished);

  // The GPU is late: nothing reaches the output before the fence.
  r.d.gpuRetiredFence = 40;
  const size_t requests = r.d.dpu.frames.size();
  r.show(r.c, 41);
  r.d.settle();
  r.d.frame();
  r.d.settle();
  CHECK(r.d.dpu.frames.size() == requests && r.d.fUnfinished);
  // A cursor swap meanwhile must not leave the owed frame behind, nor show it before its fence.
  r.cursor(&r.arrow, 9, 9);
  r.d.settle();
  CHECK(r.d.dpu.frames.size() == requests && r.d.fUnfinished && r.d.dpu.picture == &r.a);
  r.d.gpuRetiredFence = 41;
  r.d.frame();
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.c && r.d.dpu.glyph == &r.arrow && !r.d.fUnfinished);
  // A surface the family has not handed over.
  r.d.fDirectSlots = 1;
  r.show(r.b, 0, false);
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.c && r.d.fUnfinished);
  r.d.fDirectReadySlots = 1;
  r.d.frame();
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.b && !r.d.fUnfinished);

  // A frame that the output can never take (its size, its format, ...) is offered once. The one before stays, the vsync interrupt and the
  // copy thread rest, a pointer move is not held up by it, and the next frame is shown.
  for (uint32_t why : {kPianoDpuFlipFormat, kPianoDpuFlipPlanes, kPianoDpuFlipSize, kPianoDpuFlipStride, kPianoDpuFlipAlign}) {
    Rig q;
    q.show(q.a);
    q.d.settle();
    q.d.dpu.refuseFrames = 1000;
    q.d.dpu.refusal = why;
    q.show(q.b);
    q.d.settle();
    const size_t offered = q.d.dpu.frames.size();
    for (unsigned i = 0; i < 200; ++i) q.d.frame(), q.d.settle();
    CHECK(q.d.dpu.frames.size() == offered && !q.d.fUnfinished && !q.d.dpu.armed);
    CHECK(q.d.dpu.picture == &q.a && q.d.completed.size() == 2);
    q.d.dpu.refuseFrames = 0;
    q.cursor(&q.arrow, 1, 1);
    q.d.settle();
    CHECK(q.d.dpu.picture == &q.a && q.d.dpu.glyph == &q.arrow);
    q.show(q.c);
    q.d.settle();
    CHECK(q.d.dpu.picture == &q.c && !q.d.fUnfinished);
  }
}

// At rest there is no vsync interrupt and no timer; a swap starts it again.
static void idle()
{
  Rig r;
  r.show(r.a);
  r.d.settle();
  CHECK(r.d.dpu.armed);
  unsigned frames = 0;
  while (r.d.dpu.armed && frames < 60) { r.d.frame(); ++frames; }
  CHECK(!r.d.dpu.armed && frames == goptimed::VblankPhase::kIdleFrames + 1);
  r.d.timerFires();   // the last leash
  CHECK(!r.d.timer.ms && r.d.state.dpHeadWatching && !r.d.fVblankDead);
  r.show(r.b);
  CHECK(r.d.dpu.armed && r.d.timer.ms == 250);
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.b);
  // While frames keep coming it stays.
  for (unsigned i = 0; i < 40; ++i) {
    r.show(i & 1 ? r.a : r.b);
    r.d.settle();
    r.d.frame();
    CHECK(r.d.dpu.armed);
  }
  // Without the head watch the timer has to look: 4 ms while plugged.
  Rig polled(false);
  polled.d.dpu.watchRefused = true;
  polled.connect();
  polled.d.timerFires();
  CHECK(polled.d.dpu.armed);
  for (unsigned i = 0; i < 6; ++i) polled.d.frame();
  polled.d.timerFires();
  CHECK(!polled.d.dpu.armed && polled.d.timer.ms == 4);
  gDisplay = &r.d;
}

// An INTF0 that never fires: three leashes, then the 4 ms poll, and frames go on.
static void silentVsync()
{
  Rig r;
  for (unsigned i = 0; i < 3; ++i) {
    r.show(i & 1 ? r.b : r.a);   // something moves, so the client stays
    CHECK(!r.d.fVblankDead);
    r.d.timerFires();
    r.d.settle();
  }
  CHECK(r.d.fVblankDead && !r.d.fVblankArmed && r.d.timer.ms == 4);
  r.show(r.c);
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.c);
}

// The display sleeps with the link down and wakes: it stays plugged, is owed nothing meanwhile, and shows the frame of the moment.
static void sleep()
{
  Rig r;
  r.swap({.mask = 3, .surface = {&r.a, &r.arrow}, .x1 = 3, .y1 = 4});
  r.d.settle();
  r.d.powerDp(false);
  CHECK(r.d.dp.powers == std::vector<bool>{false});
  r.d.dpu.dark();
  r.d.headEvent();
  CHECK(r.d.fPlugged && r.d.plugs.size() == 1 && !r.d.dpu.armed);
  for (unsigned i = 0; i < 4; ++i) r.d.timerFires();
  CHECK(!r.d.timer.ms && !r.d.fVblankDead);
  r.show(r.b);
  r.d.settle();
  CHECK(r.d.completed.size() == 2 && !r.d.fUnfinished && !r.d.dpu.armed && !r.d.dpu.picture);
  r.d.powerDp(true);
  CHECK(r.d.dp.powers == (std::vector<bool>{false, true}));
  r.d.dpu.lit();
  r.d.headEvent();
  CHECK(r.d.dpGeneration() == 2 && r.d.plugs.size() == 1);
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.b && r.d.dpu.glyph == &r.arrow && !r.d.fUnfinished);
  // At rest, asleep, and a swap that comes before the head is seen dark: its vsync is not live, which is not a fault of the client.
  for (unsigned i = 0; r.d.dpu.armed; ++i) { REQUIRE(i < 60); r.d.frame(); }
  r.d.dpu.dark();
  r.show(r.c);
  CHECK(!r.d.fVblankDead);
  r.d.settle();
  r.d.headEvent();
  r.d.dpu.lit();
  r.d.headEvent();
  r.d.settle();
  CHECK(r.d.dpu.picture == &r.c && r.d.dpu.armed);
  // Asleep and awake again while a job of the old link is on its way: the new link still gets a frame.
  r.d.dpu.during = [](NativeGopDisplay &d) { d.dpu.dark(); d.dpu.lit(); d.headEvent(); };
  r.show(r.a);
  r.d.settle();
  r.d.frame();
  r.d.settle();
  CHECK(r.d.dpGeneration() == 4 && r.d.dpu.picture == &r.a && r.d.plugs.size() == 1);
}

// Unplugged with one swap at the worker and others behind it: the display goes, every swap ends, and the next one is new.
static void unplug()
{
  Rig r;
  r.show(r.a);
  r.show(r.b);
  r.show(r.c);
  r.d.dpu.gone();
  r.d.headEvent();
  CHECK(r.d.plugs == (std::vector<unsigned>{1, 0}) && !r.d.fPlugged && !r.d.dpGeneration() && r.d.dropped.size() == 3 && !r.d.dpu.armed);
  CHECK(r.a.refs == 1 && r.b.refs == 1 && r.c.refs == 1);
  r.d.timerFires();
  CHECK(!r.d.timer.ms);
  r.announce(5, kHd, 200, 8);
  r.d.headEvent();
  CHECK(r.d.plugs == (std::vector<unsigned>{1, 0, 1}) && r.d.fVideo.v_width == 1920 && r.d.dpGeneration() == 5);
  IOSurface small{1920, 1080};
  r.show(small);
  r.d.settle();
  CHECK(r.d.dpu.picture == &small);
  // Pulled while the worker is inside the DPU: the head waits for the worker, then goes.
  r.d.dpu.during = [](NativeGopDisplay &d) { d.dpu.gone(); d.headEvent(); CHECK(d.fPlugged); };
  r.show(small);
  r.d.settle();
  for (unsigned i = 0; i < 3; ++i) r.d.timerFires();
  CHECK(!r.d.fPlugged && r.d.plugs.back() == 0 && small.refs == 1);
}

// Another display, or the same one in another mode, is another display to macOS: unplug, then plug.
static void replaced()
{
  Rig r;
  r.show(r.a);
  r.d.settle();
  r.announce(2, kUhd, 100, 9);
  r.d.headEvent();
  CHECK(r.d.plugs == (std::vector<unsigned>{1, 0}));
  r.d.timerFires();
  CHECK(r.d.plugs == (std::vector<unsigned>{1, 0, 1}) && r.d.fDpMode.sink.product == 9);
  r.announce(3, kHd, 200, 9);
  r.d.headEvent();
  r.d.timerFires();
  CHECK(r.d.plugs == (std::vector<unsigned>{1, 0, 1, 0, 1}) && r.d.fVideo.v_width == 1920);
}

// A mode the display does not take. WindowServer has no mode of it left after the error, so it is unplugged and plugged, without that
// mode as long as it stays; a link that was down is not the mode's fault (W-658).
static void refusedMode()
{
  using List = std::vector<uint32_t>;
  struct Case { const char *name; IOReturn status; IOReturn (*answer)(NativeGopDisplay &, pianodpd::Request &); List after; };
  const Case cases[] = {
      {"the mode before is back", kIOReturnAborted, [](NativeGopDisplay &d, pianodpd::Request &r) {
         d.dpu.dark();
         d.dpu.lit();
         r.head = d.dpu.head;
         return kIOReturnAborted; }, {100}},
      {"nothing was touched", kIOReturnBusy, [](NativeGopDisplay &, pianodpd::Request &) { return kIOReturnBusy; }, {100}},
      {"the link was down", kIOReturnOffline, [](NativeGopDisplay &d, pianodpd::Request &) { d.dpu.dark(); d.dpu.lit(); return kIOReturnOffline; }, {100, 200}},
  };
  for (const auto &c : cases) {
    Rig r(false);
    r.announce(1);
    r.d.dpu.modes.push_back({kHd, 200});
    r.d.headEvent();
    REQUIRE((r.d.offered == List{100, 200}));
    r.show(r.a);
    r.d.settle();
    r.d.dp.setMode = c.answer;
    CHECK(r.d.choose(200) == c.status && r.d.plugs == (std::vector<unsigned>{1, 0}) && !r.d.paused);
    r.d.timerFires();
    if (r.d.offered != c.after || r.d.plugs != std::vector<unsigned>{1, 0, 1}) {
      CHECK(!"the display is back with its modes");
      std::fprintf(stderr, "  %s\n", c.name);
      continue;
    }
    CHECK(r.d.fVideo.v_width == 3840 && r.d.dpGeneration() == r.d.dpu.head.generation);
    r.show(r.b);
    r.d.settle();
    CHECK(r.d.dpu.picture == &r.b);
    // Plugged in anew it has every mode again.
    auto modes = r.d.dpu.modes;
    r.d.dpu.gone();
    r.d.headEvent();
    r.d.timerFires();
    r.announce(9);
    r.d.dpu.modes = modes;
    r.d.headEvent();
    CHECK((r.d.offered == List{100, 200}));
    // And takes the mode: no plug.
    r.d.dp.setMode = [](NativeGopDisplay &d, pianodpd::Request &q) {
      d.dpu.lit();
      d.dpu.head.mode = kHd;
      d.dpu.head.timingId = q.timingId;
      q.head = d.dpu.head;
      return kIOReturnSuccess;
    };
    const auto plugs = r.d.plugs;
    CHECK(r.d.choose(200) == kIOReturnSuccess && r.d.fVideo.v_width == 1920);
    r.d.timerFires();
    CHECK(r.d.plugs == plugs && r.d.offered.size() == 2 && r.d.dpGeneration() == 10);
  }
  // Neither mode came up, and the display engine keeps the stream: the display is gone, with the cable in and without it.
  Rig r(false);
  r.announce(1);
  r.d.dpu.modes.push_back({kHd, 200});
  r.d.headEvent();
  r.d.dp.setMode = [](NativeGopDisplay &d, pianodpd::Request &) { d.dpu.dark(); return kIOReturnAborted; };
  CHECK(r.d.choose(200) == kIOReturnAborted);
  for (unsigned i = 0; i < 3; ++i) { r.d.headEvent(); r.d.timerFires(); }
  CHECK(r.d.plugs == (std::vector<unsigned>{1, 0}) && !r.d.fPlugged);
  r.d.dpu.lit();   // a later try of the port
  r.d.headEvent();
  CHECK(r.d.plugs == (std::vector<unsigned>{1, 0, 1}) && r.d.offered == List{100});
  // The worker does not stop for the change.
  r.d.workerStuck = true;
  CHECK(r.d.choose(100) == kIOReturnSuccess);   // it runs in that one
  r.d.dpu.modes.push_back({kHd, 300});
  r.d.dpu.gone();
  r.d.headEvent();
  r.announce(20);
  r.d.dpu.modes.push_back({kHd, 200});
  r.d.headEvent();
  CHECK(r.d.choose(200) == kIOReturnBusy && r.d.plugs.back() == 0);
  r.d.timerFires();
  CHECK(r.d.plugs.back() == 1 && r.d.offered == List{100});
}

// A cable that was in before the DPU served, a display that comes up asleep, and a DPU whose lock is taken.
static void late()
{
  Rig r(false);
  r.d.timerFires();
  CHECK(r.d.plugs.empty() && !r.d.timer.ms);   // the watch brings the next look
  r.announce(1);
  r.d.dpu.head.dark = true;
  r.d.headEvent();
  CHECK(r.d.plugs.empty());
  r.d.dpu.head.dark = false;
  r.d.dpu.headBusy = true;
  r.d.headEvent();
  CHECK(r.d.plugs.empty() && r.d.timer.ms == 50);
  r.d.dpu.headBusy = false;
  r.d.timerFires();
  CHECK(r.d.fPlugged && r.d.plugs == std::vector<unsigned>{1});
}

// WindowServer hears when each picture was on the output and how long the display shows one, at the display's own rate; nothing of a
// picture that was not (W-511).
static void frameInfo()
{
  for (const auto &[refresh, hz] : {std::pair{60u << 16, 60u}, {3928359u, 60u}, {30u << 16, 30u}, {120u << 16, 120u}, {144u << 16, 144u}}) {
    Rig r(false);
    auto mode = kUhd;
    mode.refresh16_16 = refresh;
    r.announce(1, mode);
    r.d.headEvent();
    REQUIRE(r.d.fPlugged && r.d.fRefreshHz == hz);
    const uint64_t period = (1000000000ull << 16) / refresh;
    r.d.dpu.latchAfter = 3000000;
    uint64_t latch = nowAbs + 3000000 + kAsleepAbs;
    const auto expected = [&] { return gopframeinfo::stamp(latch, period, int64_t(gopframeinfo::ratePhaseUs(0, hz)) * 1000); };
    r.show(r.a);
    r.d.settle();
    REQUIRE(r.d.told.size() == 1);
    CHECK(r.d.told[0].swap == 1 && r.d.told[0].time == expected() && r.d.told[0].period == period);
    // Another picture: a refresh later.
    latch = nowAbs + 3000000 + kAsleepAbs;
    r.show(r.b);
    r.d.settle();
    CHECK(r.d.told.back().swap == 2 && r.d.told.back().time == expected());
    // Only the cursor, a picture that is there already, a refused one: no time.
    r.cursor(&r.arrow, 5, 5);
    r.d.settle();
    CHECK(r.d.told.back().swap == 3 && !r.d.told.back().time);
    r.d.dpu.sameRegisters = true;
    r.show(r.b);
    r.d.settle();
    r.d.dpu.sameRegisters = false;
    CHECK(r.d.told.back().swap == 4 && !r.d.told.back().time);
    r.d.dpu.refuseFrames = 1;
    r.show(r.a);
    r.d.settle();
    CHECK(r.d.told.back().swap == 5 && !r.d.told.back().time);
    // The vsync's client is off or dead: when the worker saw the latch. An old stamp is not this latch's.
    r.d.dpu.vsyncStamp = nullptr;
    r.d.fTimedVblankStamp = nowAbs - 2 * period;
    latch = nowAbs + 3000000 + 40 + kAsleepAbs;
    r.show(r.c);
    r.d.settle();
    CHECK(r.d.told.back().swap == 6 && r.d.told.back().time == expected());
    r.d.fFrameInfoSend = 0;   // machdep.native_gop_frame_info_send
    r.show(r.a);
    r.d.settle();
    CHECK(!r.d.told.back().time);
  }
}

int main()
{
  frameInfo();
  frames();
  cursorPlane();
  retries();
  idle();
  silentVsync();
  sleep();
  unplug();
  replaced();
  late();
  refusedMode();
  std::printf("NativeGopDisplay physical display: 11 scenarios, %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
'''
with tempfile.TemporaryDirectory() as temp:
    source = Path(temp) / 'external.cpp'
    source.write_text('#include "external_fixture.h"\n#include <memory>\n#include <utility>\n' + '\n'.join(parts) + main)
    binary = source.with_suffix('')
    flags = shlex.split(os.environ.get('GOP_EXTERNAL_CXXFLAGS', '-fsanitize=address,undefined -fno-sanitize-recover=all'))
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O0', '-Wall', '-Wextra', '-Werror', '-Wno-four-char-constants',
                    '-Wno-unused-function', *flags, '-DPIANO_GOP_IOSURFACE_LAYOUT=1',
                    '-I', tests, source, '-o', binary], check=True)
    raise SystemExit(subprocess.run([binary]).returncode)
