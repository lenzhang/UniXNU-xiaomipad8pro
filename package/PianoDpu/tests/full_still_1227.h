// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/soc/display/Sm8750Dpu/tests/{dpu_flip_host.cpp,dpu_refresh_host.cpp}.
// Integrated into dpu_flip_host.cpp with Piano's real Flipper and register models.
#pragma once
#include "DpuStill.h"

namespace fullstill {
using slices::intfReg;
using slices::dsiReg;
using slices::ctlReg;

unsigned checks;
#define VERIFY(c) do { ++checks; CHECK(c); } while (0)

void gate()
{
  // Pure VblankGate state machine.
  idle::VblankGate g;
  VERIFY(!g.wanted() && !g.enabled);
  VERIFY(g.beginFlip(0) && g.enabled && g.wanted());
  VERIFY(g.endFlip() && !g.enabled && !g.wanted());

  // With keep-alive frames: stays enabled after endFlip, turns off after N idle IRQs.
  VERIFY(g.beginFlip(3) && g.enabled && g.idleLeft == 3);
  VERIFY(!g.endFlip() && g.enabled && g.idleLeft == 3);
  VERIFY(!g.onVsyncIrq() && g.enabled && g.idleLeft == 2);
  VERIFY(!g.onVsyncIrq() && g.enabled && g.idleLeft == 1);
  VERIFY(g.onVsyncIrq() && !g.enabled && g.idleLeft == 0);
  VERIFY(!g.onVsyncIrq() && !g.enabled);

  // Activity extends idle window and re-arms if off.
  VERIFY(g.activity(2) && g.enabled && g.idleLeft == 2);
  VERIFY(!g.activity(1) && g.idleLeft == 2);
  VERIFY(g.beginFlip(4) == false && g.enabled && g.idleLeft == 4);  // already enabled: no re-arm needed
  VERIFY(!g.onVsyncIrq() && g.enabled && g.idleLeft == 4);         // flipBusy freezes idle countdown
  VERIFY(!g.endFlip() && g.enabled);
  VERIFY(g.disable() && !g.enabled && g.idleLeft == 0);
}

// The panel in lines: picture, front porch, wrap. Both periods are taken with the flush; AVR_CONTROL decides at the first porch line
// how long that porch gets. A store that changes it in the porch is what resets the touch controller: counted in cuts.
// Where the vsync interrupt comes in a long frame is not known for this tablet, so every case runs with each of the three.
enum class Irq { wrap, lateFetch, nominalFetch };   // the wrap; 67 lines before it; line 2243 whatever the porch
constexpr Irq kIrqs[] = {Irq::wrap, Irq::lateFetch, Irq::nominalFetch};
Irq gIrq = Irq::wrap;

struct Panel : Rig {
  static constexpr uint32_t pixelHz = 159667200;
  static constexpr uint32_t longClocks = pixelHz / 60, longUs = 1000000 / 60 + 1;
  static constexpr unsigned kLead = 67, kLag = 12;   // INTF2 runs up to 12 lines behind INTF1
  unsigned h = 576, base = 2310;
  uint32_t lines = 2310, elapsed = 2310, live[2]{};   // this frame's lines (known from its porch on), the last frame's
  uint64_t start_ = 0, refuse = 0;
  unsigned cuts = 0, enters = 0, leaves = 0, irqStarts = 0;

  explicit Panel(bool irq = true)
  {
    hw.irq = irq;
    VERIFY(readyCursor(*this));
    hw.events[0].run = [&] { f.still.look(); };
    hw.events[1].run = [&] { porch(); };
    hw.events[2].run = [&] { wrap(); };
    setMode(120);
    hw.beforeFrame = [&] {
      for (unsigned i = 1; i <= 2; ++i)
        if ((dpu.pendingFlush & slices::kFlushIntf) && !dpu.latchNever && (dpu.rd(ctlReg(0, kCtlIntfFlush)) & (1u << i)))
          live[i - 1] = dpu.rd(intfReg(i, kIntfAvrVtotal));
    };
    hw.delivered = [&](uint32_t bits) {
      if (bits & kVsyncIntf1) {
        ++irqStarts;
        f.still.frameStarted();
      }
    };
    hw.afterFrame = [&] { hw.nextFrame = UINT64_MAX / 2; };   // the porch says when the next one is
    hw.observeRead = [&](uint64_t pa, uint32_t v) {
      for (unsigned i = 1; i <= 2; ++i)
        if (pa == intfReg(i, kIntfLineCount)) return lineOf(i);
      return v;
    };
    hw.observeWrite = [&](uint64_t pa, uint32_t value) {
      for (unsigned i = 1; i <= 2; ++i) {
        if (pa != intfReg(i, kIntfAvrControl) || value == dpu.rd(pa)) continue;
        ++(value ? enters : leaves);
        if (lineOf(i) >= slices::kVActiveEnd) ++cuts;
      }
    };
  }
  uint64_t lineUs(uint64_t n) const { return (n * h * 1000000 + pixelHz - 1) / pixelHz; }
  unsigned lineOf(unsigned link) const
  {
    const unsigned n = unsigned((hw.now - start_) * pixelHz / h / 1000000);
    return link == 1 ? n : n >= kLag ? n - kLag : elapsed - kLag + n;
  }
  void frameAt(uint64_t at)
  {
    start_ = at;
    hw.events[1].due = at + lineUs(slices::kVActiveEnd);
    hw.events[2].due = 0;
    hw.nextFrame = UINT64_MAX / 2;
  }
  void porch()
  {
    const uint32_t a = dpu.rd(intfReg(1, kIntfAvrControl)), b = dpu.rd(intfReg(2, kIntfAvrControl));
    VERIFY(a == b && (!a || (live[0] == longClocks && live[1] == longClocks)));
    lines = a ? longClocks / h : base;
    hw.events[2].due = start_ + lineUs(lines);
    if (gIrq != Irq::wrap) hw.nextFrame = start_ + lineUs(gIrq == Irq::nominalFetch ? base - kLead : lines - kLead);
  }
  void wrap()
  {
    elapsed = lines;
    frameAt(hw.events[2].due ? hw.events[2].due : hw.now);
    if (gIrq == Irq::wrap) hw.nextFrame = hw.now;
  }
  void setMode(unsigned hz)
  {
    base = modeVtotal(*modes::modeByHz(hz));
    h = pixelHz / hz / base;
    for (unsigned i = 1; i <= 2; ++i) {
      dpu.regs[intfReg(i, kIntfHsyncCtl)] = h << 16 | 16;
      dpu.regs[intfReg(i, kIntfVsyncPeriod)] = h * base;
      dpu.regs[intfReg(i, kIntfAvrMode)] = 7;
      dpu.regs[dsiReg(i - 1, kDsiVidCfg0)] = 0x41;
    }
    lines = elapsed = base;
    frameAt(hw.now);
  }
  uint32_t rd(uint64_t pa) { return dpu.rd(pa); }
  bool wr(uint64_t pa, uint32_t value)
  {
    if (pa == refuse || !slices::storeAllowed(pa, value, true)) return false;
    hw.wr(pa, value);
    return true;
  }
  void delayUs(uint32_t us) { hw.delayUs(us); }
  void sleepMs(uint32_t ms) { hw.sleepMs(ms); }
  uint64_t nowUs() { return hw.now; }
  void start(unsigned hz)
  {
    setMode(hz);
    f.still.resume(hz, [&](unsigned ctl, unsigned rate) { return idle::prepareStill(*this, ctl, rate); });
  }
  void advance(unsigned frames)   // to the n-th next wrap
  {
    for (const unsigned from = starts; starts - from < frames;) step();
  }
  void step()
  {
    const uint64_t was = start_;
    while (start_ == was) hw.advance(100);
    ++starts;
  }
  unsigned starts = 0;
  void quiet() { advance(16); }   // 12 interrupts, the look, a whole long frame
  void line(unsigned n)           // that line of this frame, or of the next one
  {
    if (lineOf(1) >= n) step();
    hw.advance(start_ + lineUs(n) - hw.now);
  }
  bool longScan() { return rd(intfReg(1, kIntfAvrControl)) == 1 && rd(intfReg(2, kIntfAvrControl)) == 1 && f.still.longFrame(); }
  bool normal() { return !rd(intfReg(1, kIntfAvrControl)) && !rd(intfReg(2, kIntfAvrControl)) && !f.still.longFrame(); }
  void activity() { f.still.activity(); }
  void input() { f.still.input(); }
  unsigned full() const { return longClocks / h; }
};

// HyperOS's own numbers for both panels (the live device tree of a BOE tablet, mi,mdss-dsi-supported-fps-list): the 120 Hz timing is
// stretched to 60 Hz and no further; 50, 48 and 30 Hz belong to the 90 Hz timing and its own B2/B3 words. A still picture was at
// 50 or 60 Hz, never at 30. So no long frame here may leave the panel longer without a scan than 48 Hz in the 90 Hz timing does.
void stockPorch()
{
  constexpr unsigned kScan = kVsync + kVbp + kPanelHeight, kPorch48Us = 1000000 / 48 - kScan * 768 * 10 / 1597;   // 10.1 ms
  for (unsigned hz : {144u, 120u, 90u, 60u}) {
    Panel p;
    p.start(hz);
    p.quiet();
    const unsigned porchUs = unsigned(uint64_t(p.elapsed - kScan) * p.h * 1000 / 159667);
    std::printf("still %u Hz: a long frame has %u lines, %u us of them without a scan\n", hz, p.elapsed, porchUs);
    VERIFY(porchUs <= kPorch48Us);
    if (hz == 120) VERIFY(p.longScan() && p.elapsed == modeVtotal(*modes::modeByHz(60)) && p.h == 576);
  }
}

void modesAndInput()
{
  for (unsigned hz : {144u, 120u, 90u}) {
    Panel p;
    const unsigned before = p.dpu.flushWrites;
    p.start(hz);
    VERIFY(!p.dpu.pendingFlush && p.dpu.flushWrites == before + 1);
    for (unsigned l = 0; l < 2; ++l) {
      VERIFY(p.rd(dsiReg(l, kDsiVidCfg0)) == (0x41u | (1u << 29)));
      VERIFY(p.rd(intfReg(l + 1, kIntfAvrMode)) == 0 && p.live[l] == 2661120);
    }
    p.advance(10);
    VERIFY(p.normal() && (p.dpu.en & kVsyncIntf1));
    p.advance(6);
    VERIFY(p.longScan() && !(p.dpu.en & kVsyncIntf1) && p.enters == 2);
    const unsigned irqs = p.irqStarts;
    p.advance(3);
    VERIFY(p.irqStarts == irqs && p.enters == 2 && p.dpu.flushWrites == before + 1 && p.elapsed == p.full());

    // In the porch: that frame goes to its end, and the one after it is an ordinary one.
    p.line(p.base + (p.full() - p.base) / 2);
    p.activity();
    VERIFY(p.longScan() && !p.leaves && p.f.bondedDirect());
    VERIFY(p.f.still.vblank.idleLeft == idle::kQuietFrames && (p.dpu.en & kVsyncIntf1));
    p.advance(1);
    VERIFY(p.elapsed == p.full());
    p.advance(1);
    VERIFY(p.normal() && p.leaves == 2 && p.elapsed == p.base && p.rd(intfReg(1, kIntfVsyncPeriod)) == p.h * p.base);
    VERIFY(p.f.still.stats.exits == 1 && !p.f.still.stats.atOnce && p.f.still.stats.lastUs < p.longUs + 3000 - p.lineUs(p.base));

    // In the picture: at once, and that very frame is an ordinary one.
    p.quiet();
    VERIFY(p.longScan());
    p.line(800);
    p.activity();
    VERIFY(p.normal() && p.f.still.stats.atOnce == 1 && p.f.still.stats.exits == 2 && p.f.bondedDirect());
    p.advance(1);
    VERIFY(p.elapsed == p.base);
    VERIFY(!p.cuts && !p.f.still.stats.lost);
    std::printf("still %u Hz: %u clocks/line; %u lines, long %u; longest wait %u us; cuts %u\n", hz, p.h, p.base, p.full(),
                p.f.still.stats.maxUs, p.cuts);
  }
}

// The longest wait for the selected rate over a whole long frame of touches, and that none cuts a porch.
void everyLine()
{
  for (unsigned hz : {144u, 120u, 90u}) {
    Panel p;
    p.start(hz);
    unsigned waited = 0, n = 0;
    for (unsigned line = 5; line < p.full(); line += 97, ++n) {
      p.quiet();
      VERIFY(p.longScan());
      p.line(line);
      const uint64_t at = p.hw.now;
      p.activity();
      const bool picture = line < idle::kPictureEnd;
      VERIFY(p.normal() == (picture && line >= Panel::kLag));
      p.step();
      if (p.start_ - at > waited) waited = unsigned(p.start_ - at);
      VERIFY(p.elapsed == (picture ? p.base : p.full()));
      p.step();
      VERIFY(p.normal() && p.elapsed == p.base);
    }
    const uint64_t rest = p.longUs - p.lineUs(idle::kPictureEnd - Panel::kLag), frame = p.lineUs(p.base);   // of the long frame, or one frame
    VERIFY(!p.cuts && !p.f.still.stats.lost && waited <= (rest > frame ? rest : frame));
    std::printf("still %u Hz: %u touches over a long frame; the next frame starts within %u us (1 frame: %llu us)\n", hz, n, waited,
                (unsigned long long)p.lineUs(p.base));
  }
}

void inputHolds()
{
  Panel p;
  p.start(120);
  p.quiet();
  VERIFY(p.longScan());
  p.input();
  VERIFY(p.f.still.vblank.idleLeft == 240);
  for (unsigned i = 0; i < 10; ++i) {   // a key every 1.5 s: each finds the selected rate
    p.hw.advance(1500000);
    VERIFY(p.normal());
    p.input();
  }
  VERIFY(p.f.still.stats.exits == 1);
  p.activity();                          // a picture does not shorten it
  VERIFY(p.f.still.vblank.idleLeft == 240);
  p.hw.advance(1900000);
  VERIFY(p.normal());
  p.hw.advance(200000);
  VERIFY(p.longScan() && !p.cuts);
  // A picture with no input: a tenth of a second.
  p.activity();
  p.hw.advance(190000);
  VERIFY(p.longScan() && p.f.still.stats.exits == 2 && !p.cuts);
}

void flushAndCursor()
{
  Panel p;
  FakeSurface a(0x8d0000000ull, uint64_t(kSplashStride) * kPanelHeight);
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
  p.start(120);
  p.quiet();
  p.line(4500);
  p.dpu.writes.clear();
  auto q = req(&a);
  VERIFY(p.f.request(q) == kPianoDpuFlipShown && !p.dpu.pendingFlush);
  VERIFY(p.f.still.vblank.idleLeft >= 11);
  p.advance(2);
  VERIFY(p.normal() && p.elapsed == p.base && !p.cuts);
  p.quiet();
  VERIFY(p.longScan());
  auto show = cursorReq(&glyph);
  VERIFY(p.f.requestCursor(show) == PianoDpuCursorResult::shown);
  p.advance(2);
  VERIFY(p.normal());
  p.hw.advance(2200000);
  VERIFY(p.longScan());
  p.line(4400);
  auto move = cursorReq(&glyph, 180, 185);
  VERIFY(p.f.requestCursor(move, true) == PianoDpuCursorResult::shown && move.moved && move.flushed);
  VERIFY(p.f.still.vblank.idleLeft > 200);   // a pointer that moves is input
  p.advance(2);
  VERIFY(p.normal() && !p.dpu.pendingFlush && !p.cuts);
  p.hw.advance(2200000);
  VERIFY(p.longScan());
  p.line(3000);
  auto hide = cursorReq(nullptr);
  VERIFY(p.f.requestCursor(hide) == PianoDpuCursorResult::shown);
  p.advance(2);
  VERIFY(p.normal() && !p.cuts);
}

void video()
{
  for (unsigned rate : {24u, 30u}) {
    Panel p;
    p.start(144);
    FakeSurface a(0x8d0000000ull, uint64_t(kSplashStride) * kPanelHeight);
    FakeSurface b(0x8e0000000ull, uint64_t(kSplashStride) * kPanelHeight);
    const auto begin = p.hw.now;
    for (unsigned n = 0; n < 2 * rate; ++n) {
      p.hw.advance(begin + n * 1000000ull / rate - p.hw.now);
      auto q = req(n % 2 ? &a : &b);
      VERIFY(p.f.request(q) == kPianoDpuFlipShown && !p.enters);
    }
    p.advance(9);
    VERIFY(p.normal() && !p.enters);
    p.advance(7);
    VERIFY(p.longScan() && p.enters == 2);
  }
}

void penAndResume()
{
  Panel p;
  p.hw.clientBits = kPianoDpuVsyncIntf0;
  p.f.writeEn(p.hw.clientBits);
  p.start(144);
  p.quiet();
  p.line(5100);
  p.f.still.pen(true);
  VERIFY(p.longScan());
  p.advance(20);
  VERIFY(p.normal() && p.leaves == 2 && !p.cuts && p.dpu.en == kPianoDpuVsyncIntf0);
  p.f.still.pen(false);
  p.quiet();
  VERIFY(p.longScan());
  p.line(4400);
  VERIFY(p.f.still.hold() && p.normal() && !p.cuts);
  p.f.still.pen(true);  // held through sleep
  p.input();
  VERIFY(p.dpu.en == kPianoDpuVsyncIntf0);
  p.live[0] = p.live[1] = 0;
  p.f.still.prepared = false;
  p.start(90);
  p.quiet();
  VERIFY(p.normal() && p.live[0] == p.longClocks && p.live[1] == p.longClocks);
  p.f.still.pen(false);
  p.quiet();
  VERIFY(p.longScan() && p.full() == 3465 && p.elapsed == 3465);
  p.activity();
  p.advance(2);
  VERIFY(p.normal() && p.elapsed == 2310 && !p.cuts);
}

void boundaries()
{
  Panel p;
  p.start(120);
  p.quiet();
  // Quiet again before the long frame under way ended: nothing was written for either.
  p.line(3500);
  p.activity();
  p.f.still.ask(true);
  p.advance(2);
  VERIFY(p.longScan() && !p.leaves && p.enters == 2);
  // The other way round: activity between the last quiet frame and the look.
  p.line(3500);
  p.activity();
  p.advance(2);
  VERIFY(p.normal());
  const unsigned enters = p.enters;
  p.line(slices::kVActiveEnd + 10);
  p.f.still.ask(true);
  p.activity();
  p.hw.advance(5000);
  VERIFY(p.normal() && p.enters == enters);
  p.f.vsyncOn();
  p.advance(15);
  VERIFY(p.normal() && p.f.still.vblank.idleLeft == 12);
  p.f.vsyncOff();
  p.quiet();
  VERIFY(p.longScan());
  // hold() needs neither the interrupt nor the thread call, at any line.
  for (unsigned line : {20u, 1900u, 2000u, 2243u, 2400u, 4000u, 4600u}) {
    Panel q;
    q.start(120);
    q.quiet();
    q.line(line);
    q.hw.irqDead = true;
    q.hw.looksRun = false;
    VERIFY(q.f.still.hold() && q.normal() && !q.cuts && !q.f.still.stretches);
  }
  // Without the interrupt nothing stretches any more, and the long frame under way still ends.
  p.hw.irqDead = true;
  p.line(3500);
  p.activity();
  p.advance(2);
  VERIFY(p.normal() && !p.cuts);
  p.quiet();
  VERIFY(p.normal());
}

// Links that never read a picture line (no clock, a hung counter): bounded, counted, and the next activity asks again.
void noPictureLine()
{
  Panel p;
  p.start(120);
  p.quiet();
  VERIFY(p.longScan());
  p.line(3500);
  const auto lines = p.hw.observeRead;
  p.hw.observeRead = [&](uint64_t pa, uint32_t v) { return pa == intfReg(2, kIntfLineCount) ? UINT32_MAX : lines(pa, v); };
  p.activity();
  p.hw.advance(200000);
  VERIFY(p.longScan() && p.f.still.stats.lost == 1 && !p.f.still.looks && !p.cuts);
  VERIFY(!p.f.still.hold());
  p.hw.observeRead = lines;
  p.f.still.stretches = true;
  p.line(3500);
  p.activity();
  p.advance(2);
  VERIFY(p.normal() && !p.cuts);

  Panel off;
  off.f.still.allowed = false;
  off.start(120);
  off.advance(40);
  VERIFY(off.normal() && !off.enters && !off.f.still.prepared);
  VERIFY(off.f.still.hold());
}

void unavailable()
{
  for (unsigned problem = 0; problem < 5; ++problem) {
    Panel p(problem != 0);
    if (problem == 1) p.dpu.latchNever = true;
    if (problem == 2) p.refuse = dsiReg(1, kDsiVidCfg0);
    if (problem == 3) p.dpu.pendingFlush = 1, p.dpu.latchNever = true;
    const unsigned before = p.dpu.flushWrites;
    p.start(problem == 4 ? 60 : 120);
    p.advance(16);
    VERIFY(p.normal() && !p.enters && !p.f.still.prepared);
    VERIFY(p.dpu.flushWrites == before + (problem == 1));
  }
}

void run(const char *name, void (*fn)())
{
  const int errors = failures;
  const unsigned start = checks;
  fn();
  std::printf("still %s: %u checks, %d failures\n", name, checks - start, failures - errors);
}
#undef VERIFY
}  // namespace fullstill

static void testFullStill()
{
  using namespace fullstill;
  run("gate", gate);
  for (const Irq irq : kIrqs) {
    gIrq = irq;
    std::printf("still: the vsync interrupt %s\n", irq == Irq::wrap ? "at the wrap" : irq == Irq::lateFetch ? "67 lines before the wrap" : "at line 2243 of every frame");
    run("stock porch", stockPorch);
    run("timings and input", modesAndInput);
    run("every line", everyLine);
    run("input holds", inputHolds);
    run("flip and cursor", flushAndCursor);
    run("video", video);
    run("pen and resume", penAndResume);
    run("boundaries", boundaries);
    run("no picture line", noPictureLine);
    run("unavailable", unavailable);
  }
}
