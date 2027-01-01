// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -Wno-multichar -fsanitize=address,undefined -fno-sanitize-recover=all -I .. gop_direct_scanout_host.cpp -o /tmp/gop_direct_scanout_host && /tmp/gop_direct_scanout_host
#include "GopDesktopTiles.h"
#include "GopDirectScanout.h"
#include "GopModes.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <vector>

using namespace gopdirect;
constexpr Policy single{true, 1}, dual{true, 2};
constexpr dpu::Topology panel{true, 6};
constexpr Visibility wc{CacheMode::writeCombined, true, true, true, false};
constexpr Visibility wb{CacheMode::writeBack, true, false, false, true};

static constexpr Layer fullscreen(uint64_t id = 1)
{
  Layer l;
  l.surface = {{id, 2}, gopcompose::kFormatBGRA, 0, 4, 3200, 2136, 0, 12800, 12800 * 2136,
               Layout::linear, Fence::retired, wc};
  l.src = l.dst = {0, 0, 3200, 2136};
  l.content = Content::detached;
  l.blend = Blend::opaque;
  l.color = Color::matchingSdr;
  l.detachFlags = kSingleLayerDetach;
  l.identityTransform = l.zKnown = true;
  l.z = 5;
  return l;
}

static constexpr Layer cursor(int x = 1568)
{
  Layer l;
  l.surface = {{2, 12}, gopcompose::kFormatBGRA, 1, 4, 128, 128, 64, 512, 64 + 512 * 128,
               Layout::linear, Fence::retired, wb};
  l.src = {8, 2, 112, 124};
  l.dst = {x, 20, 112, 124};
  l.content = Content::cursor;
  l.blend = Blend::premultiplied;
  l.color = Color::matchingSdr;
  l.identityTransform = l.zKnown = true;
  l.z = 6;
  return l;
}

static void refusal(Admission a, Reason reason)
{
  assert(a.reason == reason);
  assert(a.frame.route == Route::hold && a.frame.baseSlot == kNoSlot && a.frame.overlaySlot == kNoSlot);
  assert(!a.frame.hardware.ok && a.frame.hardware.fetchActive == 0 && a.frame.hardware.flush == 0);
}

static void slotRoles()
{
  constexpr auto slot0 = admit(Layers{{fullscreen()}}, single, panel);
  static_assert(slot0.frame.route == Route::single && slot0.frame.baseSlot == 0);
  refusal(admit(Layers{{fullscreen()}}, {}, panel), Reason::disabled);
  refusal(admit(Layers{{fullscreen()}}, single, {}), Reason::hardware);
  refusal(admit({}, dual, panel), Reason::layerCount);
  refusal(admit(Layers{{fullscreen()}}, {true, 0}, panel), Reason::layerCount);
  refusal(admit(Layers{{fullscreen()}}, {true, 3}, panel), Reason::layerCount);
  for (unsigned base = 0; base < kSlots; ++base) {
    Layers layers;
    layers.slot[base] = fullscreen();
    assert(admit(layers, single, panel).frame.baseSlot == base);
    layers.slot[base].detachFlags = 0;
    refusal(admit(layers, single, panel), Reason::detachPolicy);
    assert(admit(layers, dual, panel).frame.baseSlot == base);
    for (unsigned top = 0; top < kSlots; ++top) {
      if (top == base) continue;
      layers.slot[top] = cursor();
      auto a = admit(layers, dual, panel, 3);
      assert(a.frame.route == Route::dual && a.frame.baseSlot == base && a.frame.overlaySlot == top);
      assert(a.frame.hardware.fetchActive == 0x30003 && a.frame.hardware.overlay[1].src.x == 40);
      refusal(admit(layers, dual, panel, 1), Reason::hardware);
      refusal(admit(layers, single, panel, 3), Reason::layerCount);
      layers.slot[top].z = INT32_MIN;
      refusal(admit(layers, dual, panel, 3), Reason::zOrder);
      layers.slot[top].z = layers.slot[base].z;
      refusal(admit(layers, dual, panel, 3), Reason::zOrder);
      layers.slot[top].zKnown = false;
      refusal(admit(layers, dual, panel, 3), Reason::zOrder);
      layers.slot[top] = {};
    }
  }

  // flash2242 had slot 0 off, fullscreen &BGA in slot 1 and 420v in slot 2.
  Layers moved{{{}, fullscreen(), cursor()}};
  moved.slot[1].content = Content::composed;
  moved.slot[1].surface.fourcc = gopcompose::kFormatBGRALossless;
  moved.slot[1].surface.planes = 1;
  moved.slot[1].surface.offset = 64;
  moved.slot[1].surface.allocation += 64;
  moved.slot[2].content = Content::detached;
  moved.slot[2].surface.fourcc = 0x34323076;
  refusal(admit(moved, dual, panel, 3), Reason::format);
  moved.slot[2] = {};
  moved.slot[1].content = Content::detached;
  const auto a = admit(moved, single, panel);
  assert(a.frame.route == Route::single && a.frame.baseSlot == 1 && a.frame.base.fourcc == gopcompose::kFormatBGRA);
  assert(a.frame.base.offset == 64);
  moved.slot[1].content = Content::composed;
  refusal(admit(moved, dual, panel), Reason::detachPolicy);
  moved.slot[3] = cursor(1600);
  refusal(admit(moved, dual, panel, 3), Reason::detachPolicy);
  moved.slot[3].content = Content::detached;
  assert(admit(moved, dual, panel, 2).frame.hardware.fetchActive == 0x30002);
  moved.slot[3].content = Content::composed;
  moved.slot[1].content = Content::detached;
  assert(admit(moved, dual, panel, 2).frame.route == Route::dual);
  moved.slot[3].surface.key.id = moved.slot[1].surface.key.id;
  refusal(admit(moved, dual, panel, 2), Reason::roles);
  moved.slot[3] = fullscreen(3);
  refusal(admit(moved, dual, panel, 3), Reason::roles);
  moved.slot[0] = cursor();
  refusal(admit(moved, dual, panel, 3), Reason::layerCount);
  refusal(admit(Layers{{{}, cursor()}}, dual, panel, 3), Reason::roles);
}

static void layoutsAndProofs()
{
  const auto fail = [](Layer l, Reason reason) { refusal(admit(Layers{{l}}, single, panel), reason); };
  Layer l = fullscreen();
  l.surface.width++;
  fail(l, Reason::geometry);
  l = fullscreen();
  l.identityTransform = false;
  fail(l, Reason::geometry);
  for (Color color : {Color::unknown, Color::hdr}) {
    l = fullscreen();
    l.color = color;
    fail(l, Reason::color);
  }
  l = fullscreen();
  l.surface.fence = Fence::missing;
  fail(l, Reason::missingFence);
  l.surface.fence = Fence::pending;
  fail(l, Reason::pendingFence);
  for (Visibility proof : {Visibility{}, {CacheMode::unknown, true, true, true, true},
                           {CacheMode::writeCombined, false, true, true, false},
                           {CacheMode::writeCombined, true, false, true, true},
                           {CacheMode::writeCombined, true, true, false, true},
                           {CacheMode::writeBack, true, true, true, false},
                           {CacheMode::writeBack, false, false, false, true}}) {
    l = fullscreen();
    l.surface.visibility = proof;
    fail(l, Reason::visibility);
  }
  l = fullscreen();
  l.surface.visibility = wb;
  assert(admit(Layers{{l}}, single, panel).frame.route == Route::single);

  l = fullscreen();
  l.surface.fourcc = gopcompose::kFormatBGRALossless;
  fail(l, Reason::format);
  l.surface.planes = 2;
  fail(l, Reason::format);
  l.surface.planes = 1;
  l.surface.layout = Layout::tiled;
  fail(l, Reason::format);
  l.surface.layout = Layout::unknown;
  fail(l, Reason::format);
  l.surface.layout = Layout::linear;
  l.surface.bytesPerElement = 2;
  fail(l, Reason::format);
  l = fullscreen();
  l.surface.fourcc = gopcompose::kFormatRGhA;
  fail(l, Reason::format);
  l = fullscreen();
  l.surface.planes = 2;
  fail(l, Reason::format);

  for (uint64_t row : {0ull, 12736ull, 12801ull, 65536ull, static_cast<unsigned long long>(UINT64_MAX)}) {
    l = fullscreen();
    l.surface.rowBytes = row;
    fail(l, Reason::bounds);
  }
  for (uint64_t offset : {1ull, 64ull, 12800ull * 2136ull, 1ull << 32, static_cast<unsigned long long>(UINT64_MAX)}) {
    l = fullscreen();
    l.surface.offset = offset;
    fail(l, Reason::bounds);
  }
  l = fullscreen();
  l.surface.allocation--;
  fail(l, Reason::bounds);
  l.surface.allocation = UINT64_MAX;
  fail(l, Reason::bounds);
  l = fullscreen();
  l.surface.allocation = (32u << 20) - 4096u * 4;
  l.surface.offset = l.surface.allocation - 4096 - 12800 * 2136;
  assert(admit(Layers{{l}}, single, panel).frame.route == Route::single);
  l.surface.offset += 64;
  fail(l, Reason::bounds);
  l = fullscreen();
  l.surface.rowBytes = 12864;
  l.surface.allocation = 2135 * 12864 + 12800;
  assert(admit(Layers{{l}}, single, panel).frame.route == Route::single);
  l.surface.allocation--;
  fail(l, Reason::bounds);

  for (const Rect bad : {Rect{-2, 0, 112, 124}, Rect{0, -2, 112, 124}, Rect{0, 0, 0, 124},
                        Rect{0, 0, 112, 0}, Rect{2, 1, 112, 124}, Rect{0, 0, 111, 124},
                        Rect{0, 0, 112, 123}, Rect{0, 0, 110, 124},
                        Rect{3200, 0, 112, 124}, Rect{0, 2136, 112, 124}}) {
    Layers layers{{fullscreen(), cursor()}};
    layers.slot[1].src = bad;
    refusal(admit(layers, dual, panel, 3), Reason::geometry);
    layers.slot[1] = cursor();
    layers.slot[1].dst = bad;
    refusal(admit(layers, dual, panel, 3), Reason::geometry);
  }
  Layers layers{{fullscreen(), cursor()}};
  layers.slot[1].surface.fence = Fence::missing;
  refusal(admit(layers, dual, panel, 3), Reason::missingFence);
  layers.slot[1] = cursor();
  layers.slot[1].surface.allocation--;
  refusal(admit(layers, dual, panel, 3), Reason::bounds);
  layers.slot[1] = cursor();
  layers.slot[1].blend = Blend::opaque;
  refusal(admit(layers, dual, panel, 3), Reason::roles);
}

static void swapsAndFallback()
{
  State s;
  assert(s.update({1, {{fullscreen(10)}}}));
  assert(!s.update({0x11, {{fullscreen(11)}}}));
  assert(s.revision() == 1 && s.requested().slot[0].surface.key.id == 10);
  assert(s.update({0, {{fullscreen(11)}}}));
  assert(s.revision() == 1 && s.requested().slot[0].surface.key.id == 10);
  const Decision initial = s.prepare(single, panel);
  assert(initial.transaction && initial.frame.baseSlot == 0);
  assert(s.shown().route == Route::hold);

  // Slot 0 off and slot 1 on in one swap, queued while slot 0 awaits a latch.
  assert(s.update({3, {{{}, fullscreen(11)}}}));
  assert(!s.requested().slot[0].surface.key.id);
  assert(s.prepare(dual, panel, 3).reason == Reason::inFlight);
  assert(!s.complete(initial.transaction + 1, Latch::confirmed));
  assert(!s.complete(initial.transaction, Latch::unknown));
  assert(s.prepare(single, panel).reason == Reason::inFlight);
  assert(s.complete(initial.transaction, Latch::confirmed));
  assert(s.shown().base.key.id == 10);
  const Decision moved = s.prepare(single, panel);
  assert(moved.transaction && moved.frame.baseSlot == 1 && moved.frame.base.key.id == 11);
  assert(!s.complete(initial.transaction, Latch::confirmed));
  assert(s.complete(moved.transaction, Latch::confirmed));

  for (unsigned i = 0; i < 300; ++i) {
    const int x = i % 3 == 0 ? 120 : (i % 3 == 1 ? 1568 : 1600);
    const uint32_t fetch = i % 3 == 0 ? 1 : (i % 3 == 1 ? 3 : 2);
    assert(s.update({4, {{{}, {}, cursor(x)}}}));
    const auto attached = s.prepare(dual, panel, 3);
    assert(attached.frame.route == Route::dual && attached.frame.hardware.fetchActive == (0x30000 | fetch));
    assert(attached.hardware.retiredFetch == 0 && s.complete(attached.transaction, Latch::confirmed));

    assert(s.update({4, {}}));
    const auto detached = s.prepare(dual, panel, 3);
    assert(detached.frame.route == Route::single && detached.hardware.retiredFetch == fetch);
    assert(detached.frame.hardware.fetchActive == 0x30000 && detached.frame.hardware.pipeActive == 0x30000);
    for (unsigned lm = 0; lm < 2; ++lm) {
      const auto legacy = dpu::legacyLayers(detached.frame.hardware, lm);
      assert(legacy.word[0] == 0x0100003f);
      for (unsigned ext = 1; ext < 5; ++ext) assert(legacy.word[ext] == 0);
      assert(detached.frame.hardware.lm[lm].fg[6].source == 0xc0c0);
      assert(detached.frame.hardware.lm[lm].fg[6].op == 0 && detached.frame.hardware.lm[lm].fg[6].constAlpha == 0);
    }
    assert(s.shown().route == Route::dual);
    assert(s.complete(detached.transaction, Latch::confirmed) && s.shown().route == Route::single);
  }

  assert(s.update({8, {{{}, {}, {}, cursor()}}}));
  const auto attached = s.prepare(dual, panel, 3);
  assert(s.complete(attached.transaction, Latch::confirmed) && s.shown().overlaySlot == 3);
  const auto changedTopology = s.prepare(dual, {true, 1}, 3);
  assert(changedTopology.reason == Reason::hardware && !changedTopology.transaction);
  assert(s.shown().hardware.baseStage == 6);
  Layer invalid = cursor();
  invalid.surface.layout = Layout::tiled;
  assert(s.update({8, {{{}, {}, {}, invalid}}}));
  const auto hold = s.prepare(dual, panel, 3, {s.revision() - 1, {99, 0}});
  assert(hold.reason == Reason::format && !hold.transaction && hold.frame.route == Route::hold);
  assert(s.shown().route == Route::dual && s.shown().hardware.fetchActive == 0x30003);
  const auto fallback = s.prepare(dual, panel, 3, {s.revision(), {99, 2}});
  assert(fallback.reason == Reason::format && fallback.frame.route == Route::composed);
  assert(fallback.frame.base.key.id == 99 && fallback.frame.base.key.seed == 2 && fallback.hardware.retiredFetch == 3);
  assert(fallback.frame.hardware.fetchActive == 0x30000 && fallback.hardware.flush == 0x218c3);
  assert(s.complete(fallback.transaction, Latch::restored) && s.shown().route == Route::dual);
  const auto retry = s.prepare({}, {}, 0, {s.revision(), {100, 3}});
  assert(retry.reason == Reason::disabled && retry.frame.route == Route::composed);
  assert(s.complete(retry.transaction, Latch::confirmed));
  assert(s.shown().base.key.id == 100 && s.shown().hardware.fetchActive == 0x30000);

  State off;
  const auto daily = off.prepare({}, {}, 0, {0, {8, 0}});
  assert(daily.reason == Reason::disabled && daily.frame.route == Route::composed && daily.hardware.flush == 0);
  assert(off.complete(daily.transaction, Latch::confirmed));

  Layer desktop = fullscreen(14), video = cursor();
  desktop.content = Content::composed;
  desktop.surface.fourcc = gopcompose::kFormatBGRALossless;
  desktop.surface.planes = 1;
  video.content = Content::detached;
  video.surface.fourcc = 0x34323076;
  assert(off.update({1, {{desktop}}}));
  assert(off.update({7, {{{}, desktop, video}}}));  // flash2242 slot move and unsupported video
  const auto flashHold = off.prepare(dual, panel, 3);
  assert(flashHold.reason == Reason::format && !flashHold.transaction && off.shown().base.key.id == 8);
  const auto flashComposed = off.prepare(dual, panel, 3, {off.revision(), {9, 0}});
  assert(flashComposed.frame.route == Route::composed && flashComposed.hardware.flush == 0);
  assert(off.complete(flashComposed.transaction, Latch::confirmed) && off.shown().base.key.id == 9);
}

static void compositorHandoffFallbacks()
{
  Layer desktop = fullscreen();
  desktop.content = Content::composed;
  desktop.detachFlags = 0;
  // The scanout visibility check happens on the DPU's wired pages.
  desktop.surface.visibility = {};
  unsigned attempts = 0;
  const auto submit = [&](uint32_t bootArg, uint32_t active, uint32_t changed, const Layer &l) {
    const auto reason = compositorHandoff(bootArg == 1, active, changed, l);
    if (reason == Reason::none) ++attempts;
    return reason;
  };
  for (auto arg : {0u, 2u, UINT32_MAX})
    assert(submit(arg, 1, 1, desktop) == Reason::disabled);
  assert(attempts == 0);
  assert(submit(1, 1, 1, desktop) == Reason::none);
  assert(submit(1, 3, 2, desktop) == Reason::cursor);
  assert(submit(1, 6, 7, desktop) == Reason::slotMove);
  assert(submit(1, 2, 7, desktop) == Reason::slotMove);
  assert(submit(1, 1, 2, desktop) == Reason::roles);

  Layer invalid = desktop;
  invalid.surface.fourcc = 0x34323076;
  assert(submit(1, 1, 1, invalid) == Reason::format);
  invalid = desktop;
  invalid.surface.width += 1;
  assert(submit(1, 1, 1, invalid) == Reason::geometry);
  invalid = desktop;
  invalid.surface.rowBytes += 4;
  assert(submit(1, 1, 1, invalid) == Reason::bounds);
  invalid = desktop;
  invalid.surface.offset = 4;
  assert(submit(1, 1, 1, invalid) == Reason::bounds);
  invalid = desktop;
  invalid.surface.fence = Fence::pending;
  assert(submit(1, 1, 1, invalid) == Reason::pendingFence);
  invalid.surface.fence = Fence::missing;
  assert(submit(1, 1, 1, invalid) == Reason::missingFence);
  invalid = desktop;
  invalid.surface.fourcc = gopcompose::kFormatBGRALossless;
  invalid.surface.planes = 1;
  assert(submit(1, 1, 1, invalid) == Reason::none);
  invalid.surface.layout = Layout::unknown;
  assert(submit(1, 1, 1, invalid) == Reason::format);
  assert(attempts == 2);
}

static void shadowWorkerCompletion()
{
  using namespace gopcompose;
  Job swap;
  swap.serial = 8;
  swap.kind = Job::kFull;
  Slot slot;
  Busy busy;
  uint64_t done = 7;
  const auto admitted = admitSwap(slot, busy, swap, {}, kDeferAlways);
  Job job;
  assert(admitted.waitSerial == 8 && takeJob(slot, busy, &job));

  bool producerHeld = true, canLatch = false, committed = false;
  unsigned shadowRequests = 0;
  auto compose = ShadowResult::aborted;
  const auto run = [&] {
    if (!settleShadow([&] { return compose; }, [&] {
          ++shadowRequests;
          if (!canLatch) return false;
          assert(producerHeld);
          producerHeld = false;
          return true;
        }, [&] {
          assert(!producerHeld);
          committed = true;
        }))
      return false;
    return finishJob(busy, &done, admitted.waitSerial);
  };
  assert(!run() && !shadowRequests && done == 7 && producerHeld && !committed);  // band allocation failed
  assert(busy.serial == swap.serial);
  compose = ShadowResult::complete;
  assert(!run() && shadowRequests == 1 && done == 7 && producerHeld && !committed);  // latch or TLB pending
  canLatch = true;
  assert(run() && done == swap.serial && !producerHeld && committed);

  assert(supportedShadow(1, false));  // desktop
  assert(supportedShadow(3, true));   // cursor arrival, both layers copied
  assert(!supportedShadow(3, false)); // cursor policy omits a live layer
  assert(supportedShadow(1, false));  // cursor removal
  assert(!supportedShadow(6, true));  // arbitrary slot move
  bool replaced = false;
  assert(settleShadow([] { return ShadowResult::unsupported; }, [] { return true; }, [&] { replaced = true; }));
  assert(!replaced);  // unsupported layout keeps the last complete image
}

static void leaseHandoffFallback()
{
  auto layer = fullscreen();
  unsigned direct = 0;
  const auto present = [&] { ++direct; return kPianoDpuFlipIndeterminate; };
  const auto absent = leasedHandoff(1, 1, layer, [] { return false; }, present);
  assert(absent.refusal == Reason::lease && !absent.needsShadow() && direct == 0);
  const auto invalid = leasedHandoff(3, 1, layer, [] { return true; }, present);
  assert(invalid.refusal == Reason::cursor && !invalid.needsShadow() && direct == 0);
  const auto uncertain = leasedHandoff(1, 1, layer, [] { return true; }, present);
  assert(uncertain.refusal == Reason::none && uncertain.needsShadow() && direct == 1);
  const auto shown = leasedHandoff(1, 1, layer, [] { return true; }, [] { return kPianoDpuFlipShown; });
  assert(shown.result == kPianoDpuFlipShown && shown.needsShadow());
}

static void resetDuringShadowCopy()
{
  constexpr uint64_t owner = (1ull << 63) | (1ull << 32);
  const pianodisplay::Fence target{2, owner, 0, 42, 42};
  const pianodisplay::Fence afterReset{4, owner, 42, 43, 43};
  gopcompose::Plan plan;
  plan.count = 1;
  plan.rect[0] = {1, 0, 1, 1};
  uint8_t shadow[] = {1, 2, 3, 4, 5, 6, 7, 8};
  const uint8_t staged[] = {0, 0, 0, 0, 9, 10, 11, 12};
  assert(!publishShadow(plan, shadow, staged, sizeof shadow, [&] { return afterReset.covers(target); }));
  assert(shadow[0] == 1 && shadow[4] == 5 && shadow[7] == 8);
  assert(publishShadow(plan, shadow, staged, sizeof shadow, [&] { return afterReset.covers(afterReset); }));
  assert(shadow[0] == 1 && shadow[4] == 9 && shadow[7] == 12);
}

static void allocationLayout()
{
  assert(storageLayout(false, 0) == Layout::linear);
  assert(storageLayout(true, 0) == Layout::tiled);
  assert(storageLayout(false, 1) == Layout::compressed);
  auto desktop = fullscreen();
  auto &s = desktop.surface;
  s.fourcc = gopcompose::kFormatBGRALossless;
  s.planes = 1;
  s.offset = 4096;
  s.rowBytes += 64;
  s.allocation = s.offset + s.rowBytes * s.height;
  s.layout = packedRgbLayout(Layout::compressed, s);
  PianoDpuFlipRequest request{};
  const auto present = [&] {
    fillRgbFlip(request, s, bgraFetchFormat(s));
    return kPianoDpuFlipShown;
  };
  const auto shown = leasedHandoff(1, 1, desktop, [] { return true; }, present);
  assert(shown.result == kPianoDpuFlipShown && shown.refusal == Reason::none);
  assert(request.format == gopcompose::kFormatBGRA && request.planes == 1 &&
         request.offset == 4096 && request.rowBytes == 12864);
  const auto disabled = leasedHandoff(1, 1, desktop, [] { return true; },
                                      [] { assert(false && "&BGA normalization is disabled"); return kPianoDpuFlipOff; }, false);
  assert(disabled.refusal == Reason::format && !disabled.needsShadow());

  const auto changed = leasedHandoff(1, 1, desktop, [&] {
    s.layout = Layout::tiled;
    return true;
  }, [] { assert(false && "tiled storage changed while taking the lease"); return kPianoDpuFlipOff; });
  assert(changed.refusal == Reason::format && !changed.needsShadow());
  s.layout = Layout::linear;
  desktop.identityTransform = false;
  assert(compositorHandoff(true, 1, 1, desktop) == Reason::geometry);
  desktop.identityTransform = true;
  desktop.color = Color::hdr;
  assert(compositorHandoff(true, 1, 1, desktop) == Reason::color);
  desktop.color = Color::matchingSdr;
  --s.allocation;
  s.allocation -= s.rowBytes - s.width * 4;
  assert(compositorHandoff(true, 1, 1, desktop) == Reason::bounds);
}

goptiles::Desktop goptiles::desktop;

// What a WindowServer draws was settled when it opened the GPU; the switch is for the next one.
static void desktopTilesSwitch()
{
  goptiles::Desktop d;
  assert(!d.active() && !d.connected(0) && !d.connected(88));
  d.want(true);
  assert(d.wants() && !d.active() && !d.connected(0) && !d.connected(88));   // the same one opens again: still rows
  assert(d.connected(412) && d.active() && d.connected(0));                  // the next one, and every process after it
  d.want(false);
  assert(d.active() && d.connected(412) && d.connected(0));
  assert(!d.connected(413) && !d.active());
}

static void windowServerLosslessLayout()
{
  Layer desktop = fullscreen();
  auto &s = desktop.surface;
  s.fourcc = 0x26424741;
  s.planes = 1;
  s.allocation = 27983872;
  const Surface plain = s;
  const auto describe = [](Surface s, bool tiled, uint32_t compression) {
    s.layout = storageLayout(tiled, compression);
    placeLossless(s, compression, s.allocation, goptiles::desktop.active());
    s.layout = packedRgbLayout(s.layout, s);
    return s;
  };
  // The switch off: the desktop is Direct's rows, whatever its surface advertises.
  s = describe(plain, false, 2);
  assert(s.layout == Layout::linear && !s.ubwc.compressed() && s.offset == plain.offset && s.rowBytes == plain.rowBytes);
  assert(bgraFetchFormat(s) == gopcompose::kFormatBGRA && bgraReadFormat(s) && !compressedPlane(s, 7).modifier);
  goptiles::desktop.want(true);
  assert(goptiles::desktop.connected(1));
  // Without compression '&BGA' holds rows.
  s = describe(plain, false, 0);
  assert(s.layout == Layout::linear && !s.ubwc.compressed() && bgraFetchFormat(s) == gopcompose::kFormatBGRA);
  assert(!compressedPlane(s, 7).modifier && compositorHandoff(true, 1, 1, desktop, true) == Reason::none);
  for (uint32_t compression : {1u, 2u}) {
    s = describe(plain, false, compression);
    // The panel's own frame is Direct's tiles in the surface itself: the decoder fetches them, no CPU reader does.
    assert(s.layout == Layout::compressed && s.offset == 139264 && s.rowBytes == 12800);
    assert(bgraFetchFormat(s, true) == 0x26424741 && !bgraFetchFormat(s, false) && !bgraReadFormat(s));
    PianoDpuFlipRequest request{};
    fillRgbFlip(request, s, bgraFetchFormat(s));
    const auto plane = compressedPlane(s, 9);
    assert(request.planes == 2 && request.offset == 139264 && request.rowBytes == 12800 && plane.modifier == 0x0500000000000001ull);
    assert(!plane.metaOffset && plane.metaStride == 256 && plane.metaBytes == 139264 && plane.dataBytes == 27443200 && plane.seed == 9);
    assert(compositorHandoff(true, 1, 1, desktop, true) == Reason::none);
    assert(compositorHandoff(true, 1, 1, desktop, false) == Reason::format);
    assert(compositorHandoff(true, 3, 1, desktop, true) == Reason::cursor);
    desktop.surface.fence = Fence::pending;
    assert(compositorHandoff(true, 1, 1, desktop, true) == Reason::pendingFence);
    desktop.surface.fence = Fence::retired;

    const auto tiled = describe(plain, true, compression);
    assert(tiled.layout == Layout::tiled && !tiled.ubwc.compressed() && !bgraFetchFormat(tiled) && !bgraReadFormat(tiled));
    // A surface that is not the panel's frame keeps its rows: a cursor, a scaled mode, a plane further in.
    auto rows = [&](auto change) {
      Surface other = plain;
      change(other);
      other = describe(other, false, compression);
      assert(other.layout == Layout::linear && !other.ubwc.compressed() && bgraFetchFormat(other) == gopcompose::kFormatBGRA);
    };
    rows([](Surface &o) { o.width = 128; o.height = 128; });
    rows([](Surface &o) { o.width = 2560; o.height = 1709; });
    rows([](Surface &o) { o.offset = 4096; });
    rows([](Surface &o) { o.allocation = 27582464 - 1; });   // the last tile does not fit
    const auto reject = [&](auto change) {
      Surface bad = plain;
      change(bad);
      bad = describe(bad, false, compression);
      assert(bad.layout == Layout::compressed && !bad.ubwc.compressed() && !bgraFetchFormat(bad) && !bgraReadFormat(bad));
    };
    reject([](Surface &o) { o.allocation = 27340800 - 1; });
    reject([](Surface &o) { o.offset = UINT64_MAX; });
    reject([](Surface &o) { o.bytesPerElement = 8; });
    reject([](Surface &o) { o.planes = 2; });
    reject([](Surface &o) { o.fourcc = gopcompose::kFormatBGRA; });
    reject([](Surface &o) { o.width = 128; o.height = 128; o.rowBytes = 508; });
  }
}

static void desktopUbwcGuard()
{
  // Boot 1: old pre-UBWC userland drew rows into CA's lossless-tagged surface and left no UBWC5 marker;
  // it also had no proven write-combined mode. The flip must fall back to linear rows (plane 0, offset 0).
  assert(!ubwcTiles(true, 0x400, false));
  assert(!ubwcTiles(true, 0, true));
  assert(!ubwcTiles(true, 0x700, true));
  // Boot 2: the Direct plugin marked the surface and the allocation is write-combined (IOSurface mode 0x400):
  // the panel's frame is accepted as UBWC5 tiles at data offset 139264.
  assert(ubwcTiles(true, 0x400, true));
  assert(!ubwcTiles(false, 0x400, true));
  Layer desktop = fullscreen();
  auto setup = [&](Surface &s) {
    s = {};
    s.fourcc = gopcompose::kFormatBGRALossless;
    s.planes = 1;
    s.bytesPerElement = 4;
    s.width = 3200;
    s.height = 2136;
    s.allocation = 27983872;
    s.rowBytes = 12800;
    s.layout = Layout::compressed;
  };
  Layer rows = desktop, tiles = desktop;
  setup(rows.surface);
  placeLossless(rows.surface, 2, rows.surface.allocation, ubwcTiles(true, 0x400, false));
  rows.surface.layout = packedRgbLayout(rows.surface.layout, rows.surface);
  assert(rows.surface.layout == Layout::linear && !rows.surface.ubwc.compressed() && rows.surface.offset == 0 &&
         rows.surface.rowBytes == 12800 && bgraFetchFormat(rows.surface) == gopcompose::kFormatBGRA &&
         !compressedPlane(rows.surface, 3).modifier);
  setup(tiles.surface);
  placeLossless(tiles.surface, 2, tiles.surface.allocation, ubwcTiles(true, 0x400, true));
  tiles.surface.layout = packedRgbLayout(tiles.surface.layout, tiles.surface);
  assert(tiles.surface.layout == Layout::compressed && tiles.surface.ubwc.compressed() && tiles.surface.offset == 139264 &&
         tiles.surface.rowBytes == 12800 && bgraFetchFormat(tiles.surface) == gopcompose::kFormatBGRALossless &&
         compressedPlane(tiles.surface, 3).modifier == 0x0500000000000001ull);
}

static void scaledSwapSnapshots()
{
  using namespace gopcompose;
  const gopdirect::Rect panel{0, 0, 3200, 2136};
  assert(fullPanel(panel) && !scaledBase(panel, panel, 3200, 2136).scaled());
  Pipeline pipe;
  int surface = 0, cursor = 0;
  LayerChange change;
  Slot slot;
  Job displaced;
  for (dpu::BaseSize size : {dpu::BaseSize{2700, 1800}, {3600, 2400}, {2701, 1801}, {12800, 534}}) {
    const gopdirect::Rect src{0, 0, int32_t(size.width), int32_t(size.height)};
    const auto scale = scaledBase(src, panel, size.width, size.height);
    assert(scale == size && !fullPanel(src));
    const auto frame = pipe.swapJob({.mask = 1, .surface = {&surface}, .dirty = {},
                                     .scaledWidth = scale.width, .scaledHeight = scale.height}, true, 1, true, &change);
    assert(offer(slot, frame, &displaced) != Offer::Dropped);
    const auto cursorOnly = pipe.swapJob({.mask = 2, .surface = {nullptr, &cursor}, .x1 = 5, .y1 = 7, .dirty = {}},
                                         true, 2, true, &change);
    assert(offer(slot, cursorOnly, &displaced) == Offer::Merged);
    assert(slot.job.scaledWidth == size.width && slot.job.scaledHeight == size.height && slot.job.base == &surface);
    Job refresh;
    assert(pipe.forcedRefreshJob(&refresh) && refresh.scaledWidth == size.width && refresh.scaledHeight == size.height);
  }
  assert(!scaledBase({1, 0, 2700, 1800}, panel, 2700, 1800).scaled());
  assert(!scaledBase({0, 0, 2700, 1800}, {0, 0, 3199, 2136}, 2700, 1800).scaled());
  assert(!scaledBase({0, 0, 2700, 1800}, panel, 2701, 1800).scaled());
  // Larger than the reserved framebuffer: still a desktop of another size, which the scaler does not take and the copy stretches.
  assert(scaledBase({0, 0, 4266, 2848}, panel, 4266, 2848) == (dpu::BaseSize{4266, 2848}) && !dpu::scaledStride({4266, 2848}));
  const auto back = pipe.swapJob({.mask = 1, .surface = {&surface}, .dirty = {}}, true, 3, true, &change);
  assert(offer(slot, back, &displaced) == Offer::Merged && !slot.job.scaledWidth && !slot.job.scaledHeight);
  assert(pipe.forcedRefreshJob(&slot.job) && !slot.job.scaledWidth && !slot.job.scaledHeight);
}

// The desktops System Settings offers beside the panel's own, as WindowServer draws them: rows, padded to 64 bytes.
static constexpr Layer scaledDesktop(uint32_t w, uint32_t h)
{
  Layer l = fullscreen();
  l.surface.width = w;
  l.surface.height = h;
  l.surface.rowBytes = (w * 4 + 63) & ~63u;
  l.surface.allocation = l.surface.rowBytes * h;
  l.src = {0, 0, int32_t(w), int32_t(h)};
  return l;
}
static void scaledDesktopHandoff()
{
  for (const auto size : {dpu::BaseSize{3600, 2403}, {2800, 1869}, {2400, 1602}, {2000, 1335}}) {
    const Layer good = scaledDesktop(size.width, size.height);
    const auto ask = [](const Layer &l) { return compositorHandoff(true, 3, 1, l, true, true); };
    assert(ask(good) == Reason::none && validatePixels(good, true) == Reason::none);
    assert(validatePixels(good, false) == Reason::geometry);   // never an overlay
    Layer l = good; l.surface.fourcc = gopcompose::kFormatBGRALossless; l.surface.planes = 1;
    assert(ask(l) == Reason::none);                            // rows under CA's lossless tag
    l.surface.layout = Layout::compressed;
    assert(ask(l) == Reason::format);                          // and with something else there than either end knows
    l = good; l.surface.fourcc = gopcompose::kFormatRGhA; l.surface.bytesPerElement = 8;
    assert(ask(l) == Reason::format);
    l = good; l.src.w -= 2;
    assert(ask(l) == Reason::geometry);                        // a part of it
    l = good; l.dst.x = 2; l.dst.w -= 2;
    assert(ask(l) == Reason::geometry);                        // on a part of the panel
    l = good; l.surface.allocation--;
    assert(ask(l) == Reason::bounds);
    l = good; l.surface.rowBytes += 4;
    assert(ask(l) == Reason::bounds);
    l = good; l.surface.allocation = pianodpu::smmu::kWideBytes;   // its guard pages
    assert(ask(l) == Reason::bounds);
    l = good; l.surface.fence = Fence::pending;
    assert(ask(l) == Reason::pendingFence);
  }
  // 3600x2403 is larger than a window of the panel's own frames, which keep their limit.
  assert(scaledDesktop(3600, 2403).surface.allocation > pianodpu::smmu::kSlotBytes);
  Layer own = fullscreen();
  own.surface.allocation = pianodpu::smmu::kSlotBytes;
  assert(validatePixels(own, true) == Reason::bounds);
  // Beyond the scaler's ratios.
  assert(validatePixels(scaledDesktop(13000, 534), true) == Reason::geometry);
}

// The same desktops as tiles (W-463), where their surface has the room. Linux's numbers (dpu_formats.c), not the code's own answer.
static void scaledDesktopTiles()
{
  struct Case { uint32_t w, h; uint64_t pitch, data, metaPitch, meta; };
  for (const Case &c : {Case{3600, 2403, 14592, 35254272, 256, 155648}, {2800, 1869, 11264, 21086208, 192, 94208},
                        {2400, 1602, 9728, 15720448, 192, 81920}, {2000, 1335, 8192, 11010048, 128, 45056}}) {
    const auto describe = [&](uint64_t allocation, bool tiles, uint32_t w, uint32_t h) {
      Layer l = scaledDesktop(w, h);
      Surface &s = l.surface;
      s.fourcc = gopcompose::kFormatBGRALossless;
      s.planes = 1;
      s.allocation = allocation;
      s.layout = Layout::compressed;
      placeLossless(s, 2, allocation, tiles);
      s.layout = packedRgbLayout(s.layout, s);
      return l;
    };
    const auto ask = [](const Layer &l) { return compositorHandoff(true, 3, 1, l, true, true); };
    const uint64_t need = c.meta + c.data;
    const Layer l = describe(need, true, c.w, c.h);
    const Surface &s = l.surface;
    assert(s.layout == Layout::compressed && s.offset == c.meta && s.rowBytes == c.pitch && s.ubwc.bytes == c.data);
    const auto plane = compressedPlane(s, 9);
    assert(plane.modifier == 0x0500000000000001ull && !plane.metaOffset && plane.metaStride == c.metaPitch && plane.metaBytes == c.meta &&
           plane.dataBytes == c.data && plane.seed == 9);
    assert(ask(l) == Reason::none && !bgraReadFormat(s) && bgraFetchFormat(s) == gopcompose::kFormatBGRALossless);
    assert(validatePixels(l, false) == Reason::geometry);      // never an overlay
    // No marker, a byte of room too little, or another size: rows at both ends, scanned out as they were.
    for (const Layer &rows : {describe(need, false, c.w, c.h), describe(need - 1, true, c.w, c.h), describe(need, true, c.w - 8, c.h)})
      assert(rows.surface.layout == Layout::linear && !rows.surface.ubwc.compressed() && !rows.surface.offset && ask(rows) == Reason::none);
    Layer wide = describe(pianodpu::smmu::kWideBytes, true, c.w, c.h);   // a window's guard pages
    assert(wide.surface.ubwc.compressed() && ask(wide) == Reason::bounds);
    // A driver that was not told (an older kernel) draws rows at these sizes, and tiles at the panel's own.
    const SurfacePlane drawn{SurfaceLosslessBgra, 1, 2, 0, c.w, c.h, 4, need};
    static_assert(surfacePixels({SurfaceLosslessBgra, 1, 2, 0, 3200, 2136, 4, 27983872}, true, false).compressed());
    assert(surfacePixels(drawn, true, true).compressed() && !surfacePixels(drawn, true, false).compressed() && !surfacePixels(drawn, false, true).compressed());
  }
  // The sizes are the display's own modes, and no others.
  for (unsigned eighths = 1; eighths <= 32; ++eighths) {
    const bool offered = std::find(std::begin(gopmodes::kPanelEighths), std::end(gopmodes::kPanelEighths), eighths) != std::end(gopmodes::kPanelEighths);
    assert(surfaceDesktopSize(3200 * eighths / 8, 2136 * eighths / 8, true) == offered);
    assert(surfaceDesktopSize(3200 * eighths / 8, 2136 * eighths / 8, false) == (eighths == 8));
  }
  assert(!surfaceDesktopSize(3600, 2402, true) && !surfaceDesktopSize(3599, 2403, true) && !surfaceDesktopSize(0, 0, true));
}

static void scaledCopyKeepsSourceEdges()
{
  using namespace gopcompose;
  Tables tables;
  tables.init();
  for (dpu::BaseSize size : {dpu::BaseSize{2700, 1800}, {3600, 2400}, {2701, 1801}}) {
    std::vector<uint32_t> pixels(size_t(size.width) * size.height);
    pixels.back() = 0xffabcdef;
    const uint64_t rowBytes = uint64_t(size.width) * 4;
    const RowSource source{reinterpret_cast<const uint8_t *>(pixels.data()), rowBytes, size.width, size.height, kFormatBGRA};
    std::vector<uint32_t> row(size.width + 1, 0xff004488);
    std::vector<uint8_t> scratch(size.width * 8);
    const auto plan = dpu::makePlan(panel, 0, nullptr, size);
    const uint32_t count = readBaseSpan(row.data(), scratch.data(), int32_t(size.height - 1),
                                        plan.base[0].src.x, int32_t(plan.base[1].src.right()), &source);
    convertBaseSpan(row.data(), scratch.data(), 0, int32_t(size.width), count, &source, tables);
    assert(count == size.width && row[size.width - 1] == 0xffabcdef && row.back() == 0xff004488);
  }
}

static void idleWatchdogRecovery()
{
  using namespace gopcompose;
  Pipeline pipe;
  int surface = 0;
  pipe.layers.surface[0] = &surface;
  pipe.layers.scaledWidth = 3600;
  pipe.layers.scaledHeight = 2400;
  Job job;
  assert(!pipe.refreshJob(&job));  // VBL and its refresh countdown are idle
  const auto recovery = pipe.nativeRecoveryJob();
  Slot slot;
  assert(offer(slot, recovery, &job) == Offer::Taken);
  Busy busy;
  assert(takeJob(slot, busy, &job) && job.base == &surface);
  // Drawn by runNativeRecovery, never scaled by the DPU: the size says that the copy has to stretch it (test_gop_scaled_desktop.py).
  assert(job.kind == Job::kFull && !job.flip && job.scaledWidth == 3600 && job.scaledHeight == 2400);

  constexpr uint32_t pitch = 14464, nativePitch = 12800, width = 3200, height = 2136;
  std::vector<uint32_t> source(size_t(pitch / 4) * 2400);
  for (unsigned y = 0; y < 2400; ++y)
    for (unsigned x = 0; x < 3600; ++x)
      source[y * (pitch / 4) + x] = 0xff000000 | (y << 12) | x;
  auto splash = source;
  assert(splash[nativePitch / 4] == source[3200] && splash[nativePitch / 4] != source[pitch / 4]);
  const RowSource rows{reinterpret_cast<const uint8_t *>(source.data()), pitch, 3600, 2400, kFormatBGRA};
  const auto plan = fullCopyPlan(panelRect(width, height));
  Tables tables;
  tables.init();
  std::vector<uint8_t> scratch(width * 8);
  assert(plan.full && plan.count == 1 && plan.rect[0] == panelRect(width, height));
  for (unsigned y = 0; y < height; ++y)
    composeRow(splash.data() + y * (nativePitch / 4), scratch.data(), y, 0, width, &rows, nullptr, {}, {}, tables);
  for (unsigned y = 0; y < height; ++y)
    assert(std::equal(splash.data() + y * (nativePitch / 4), splash.data() + (y + 1) * (nativePitch / 4),
                      source.data() + y * (pitch / 4)));
  std::puts("GOP idle watchdog recovery: full native image verified across 2136 rows");
}

// A linear two-plane 420v video as the fullscreen base (YUV base plane, increment 1): accepted only with allowYuv.
static constexpr Layer video(uint32_t w = 1920, uint32_t h = 1080)
{
  Layer l;
  const uint64_t pitch = (w + 63) & ~uint64_t(63), luma = pitch * h;
  l.surface = {{7, 3}, kFormat420v, 2, 1, w, h, 0, pitch, luma + pitch * (h / 2), Layout::linear, Fence::retired, wc, luma, pitch};
  l.src = {0, 0, int32_t(w), int32_t(h)};
  l.dst = {0, 0, 3200, 2136};
  l.content = Content::detached;
  l.blend = Blend::opaque;
  l.color = Color::matchingSdr;
  l.detachFlags = kSingleLayerDetach;
  l.identityTransform = l.zKnown = true;
  l.z = 5;
  return l;
}

static void videoRequests()
{
  // What NativeGopDisplay reads from a detached NV12 IOSurface becomes the layer the admission takes and the request PianoDpu serves.
  constexpr VideoSurface hd{kFormat420v, 2, 1920, 1080, 1, 0, 1920, 1920 * 1080, 1920, 0x400000, true, true};
  constexpr Layer l = videoLayer(hd, 7, 3);
  static_assert(validatePixels(l, true, true) == Reason::none && validate(l, true, true) == Reason::visibility);
  static_assert(l.surface.fence == Fence::retired && fullPanel(l.dst) && l.src.w == 1920 && l.src.h == 1080);
  static_assert(videoLayer(VideoSurface{hd.fourcc, 2, 1920, 1080, 1, 0, 1920, 1920 * 1080, 1920, 0x400000, true, false}, 7, 3).surface.fence ==
                Fence::pending);
  // Not linear, one plane, 420f, a window, an odd size: all refused by name (never admitted as a video).
  VideoSurface bad = hd;
  bad.linear = false;
  assert(validatePixels(videoLayer(bad, 7, 3), true, true) == Reason::format);
  bad = hd; bad.planes = 1;
  assert(validatePixels(videoLayer(bad, 7, 3), true, true) == Reason::format);
  bad = hd; bad.fourcc = kFormat420f;
  assert(validatePixels(videoLayer(bad, 7, 3), true, true) == Reason::format);
  bad = hd; bad.width = 1918;
  assert(validatePixels(videoLayer(bad, 7, 3), true, true) == Reason::geometry);
  bad = hd; bad.ready = false;
  assert(validatePixels(videoLayer(bad, 7, 3), true, true) == Reason::pendingFence);
  Layer window = l;
  window.dst = {100, 100, 1280, 720};
  assert(validatePixels(window, true, true) == Reason::geometry);
  // The request: the planes' offsets and pitches as the surface has them, the matrix by size, the producer's completion.
  PianoDpuVideoRequest r;
  fillVideoRequest(r, l);
  assert(r.flip.size == sizeof r && r.flip.version == kPianoDpuVideoVersion && r.flip.format == kFormat420v && r.flip.planes == 2);
  assert(r.flip.width == 1920 && r.flip.height == 1080 && r.flip.offset == 0 && r.flip.rowBytes == 1920);
  assert(r.offset1 == 1920 * 1080 && r.rowBytes1 == 1920 && r.matrix == 0 && r.producerComplete && !r.flip.surface && !r.flip.memory);
  assert(videoMatrix(1280, 720) == 0 && videoMatrix(720, 576) == 1 && videoMatrix(640, 480) == 1 && videoMatrix(3200, 2136) == 0);
  std::puts("GOP video layer: the surface becomes the admitted layer and PianoDpu's request");
}

static void yuvSurfaces()
{
  constexpr Layer v = video();
  static_assert(validatePixels(v, true, true) == Reason::none && validate(v, true, true) == Reason::none);
  static_assert(validatePixels(video(3200, 2136), true, true) == Reason::none);
  static_assert(validatePixels(video(1280, 720), true, true) == Reason::none);
  // Every existing call keeps its behaviour: the default refuses the video, multi-plane BGRA, and the live handoff never admits it.
  static_assert(validatePixels(v, true) != Reason::none && validate(v, true) != Reason::none);
  assert(compositorHandoff(true, 1, 1, v) != Reason::none);
  refusal(admit(Layers{{v}}, single, panel), Reason::format);   // a size the scaler takes, but not its pixels
  Layer twoPlane = fullscreen();
  twoPlane.surface.planes = 2;
  assert(validatePixels(twoPlane, true) == Reason::format && validatePixels(twoPlane, true, true) == Reason::format);
  assert(validatePixels(fullscreen(), true, true) == Reason::none && validatePixels(fullscreen(), true) == Reason::none);
  // 420f has no CSC table: refused as a format, and only the video-range fourcc is accepted.
  Layer full = v;
  full.surface.fourcc = kFormat420f;
  assert(validatePixels(full, true, true) == Reason::format && !yuvHasCsc(kFormat420f) && yuvHasCsc(kFormat420v));
  // Format and layout.
  for (const auto edit : std::initializer_list<void (*)(Layer &)>{
           [](Layer &l) { l.surface.planes = 1; },
           [](Layer &l) { l.surface.planes = 3; },
           [](Layer &l) { l.surface.bytesPerElement = 2; },
           [](Layer &l) { l.surface.layout = Layout::tiled; },
           [](Layer &l) { l.surface.fourcc = gopcompose::kFormatBGRA; l.surface.planes = 2; l.surface.bytesPerElement = 4; }}) {
    Layer l = v;
    edit(l);
    assert(validatePixels(l, true, true) != Reason::none);
  }
  // A video is the base only; an overlay pair (DMA) never gets one.
  assert(validatePixels(v, false, true) == Reason::format);
  // Geometry: identity, the whole luma plane to the whole panel, 4:2:0 shape, scale limits.
  Layer l = v;
  l.identityTransform = false;
  assert(validatePixels(l, true, true) == Reason::geometry);
  l = v; l.dst = {0, 0, 3200, 2134};
  assert(validatePixels(l, true, true) == Reason::geometry);
  l = v; l.src = {2, 0, 1918, 1080};
  assert(validatePixels(l, true, true) == Reason::geometry);
  l = v; l.src.w = 1918;
  assert(validatePixels(l, true, true) == Reason::geometry);
  assert(validatePixels(video(1922, 1080), true, true) == Reason::geometry);   // width not a multiple of 4: the split half has an odd origin
  assert(validatePixels(video(1920, 1081), true, true) == Reason::geometry);
  assert(validatePixels(video(640, 400), true, true) == Reason::geometry);     // more than 4x up
  l = v; l.color = Color::hdr;
  assert(validatePixels(l, true, true) == Reason::color);
  // Pitch and offsets: 64-byte rule per plane, plane 1 after plane 0, inside the allocation and the guarded window.
  l = v; l.surface.rowBytes = 1900;
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.rowBytes1 = 1900;
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.rowBytes = 1856;   // below the width
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.rowBytes1 = 1856;
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.rowBytes1 = 0x10000;
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.offset = 32;
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.offset1 += 32;
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.offset1 = 1920 * 1079;   // plane 1 inside plane 0
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.offset1 = l.surface.allocation;   // plane 1 outside the allocation
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.allocation -= 64;   // the last chroma row cut short
  assert(validatePixels(l, true, true) == Reason::bounds);
  l = v; l.surface.allocation = uint64_t(33) << 20;
  assert(validatePixels(l, true, true) == Reason::bounds);
  // The fence is the last proof, as for BGRA; the visibility proof is validate()'s.
  l = v; l.surface.fence = Fence::missing;
  assert(validatePixels(l, true, true) == Reason::missingFence);
  l = v; l.surface.fence = Fence::pending;
  assert(validatePixels(l, true, true) == Reason::pendingFence);
  l = v; l.surface.visibility = {};
  assert(validatePixels(l, true, true) == Reason::none && validate(l, true, true) == Reason::visibility);
}

int main()
{
  slotRoles();
  layoutsAndProofs();
  swapsAndFallback();
  compositorHandoffFallbacks();
  leaseHandoffFallback();
  shadowWorkerCompletion();
  resetDuringShadowCopy();
  allocationLayout();
  desktopTilesSwitch();
  windowServerLosslessLayout();
  desktopUbwcGuard();
  scaledSwapSnapshots();
  scaledDesktopHandoff();
  scaledDesktopTiles();
  scaledCopyKeepsSourceEdges();
  idleWatchdogRecovery();
  yuvSurfaces();
  videoRequests();
  std::puts("GOP direct scanout model OK");
}
