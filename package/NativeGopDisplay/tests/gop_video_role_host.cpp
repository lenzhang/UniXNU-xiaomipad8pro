// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I .. -I ../../PianoDpu gop_video_role_host.cpp -o /tmp/gop_video_role_host
// Video role, capability publication and role-form swaps.
#include "GopLayerRoles.h"
#include "PianoDpuFlipClient.h"
#include <cstdio>
#include <initializer_list>
#include <utility>

using namespace gopcompose;

static int failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

constexpr uint64_t kW = 3200, kH = 2136;
constexpr Rect whole{0, 0, 3200, 2136}, window{100, 100, 1280, 720}, none{};

static void testKinds()
{
  // Single layer: slotKind is the 6-argument function, whatever the format or destination.
  for (unsigned slot = 0; slot < kLayers; ++slot) {
    CHECK(slotKind(slot, kFormat420v, 1920, 1080, kW, kH, false, whole) == slotKind(slot, kFormat420v, 1920, 1080, kW, kH));
    CHECK(slotKind(slot, kFormat420v, 1920, 1080, kW, kH, false, whole) == SlotKind::other);
    CHECK(slotKind(slot, kFormatBGRALossless, kW, kH, kW, kH, false, whole) == SlotKind::base);
    CHECK(slotKind(slot, kFormatBGRA, 64, 64, kW, kH, false, none) == SlotKind::cursor);
  }
  // Split layers: base and cursor are unaffected (any destination), a fullscreen 420v in a pass-through slot is the video.
  for (unsigned slot = 0; slot < kLayers; ++slot) {
    CHECK(slotKind(slot, kFormatBGRALossless, kW, kH, kW, kH, true, whole) == SlotKind::base);
    CHECK(slotKind(slot, kFormatBGRA, kW, kH, kW, kH, true, window) == SlotKind::base);
    CHECK(slotKind(slot, kFormatBGRA, 128, 128, kW, kH, true, window) == SlotKind::cursor);
    CHECK(slotKind(slot, kFormatBGRA, 128, 128, kW, kH, true, whole) == SlotKind::cursor);   // never collides with the cursor role
    const bool pass = slot >= kFirstPassThroughSlot;
    CHECK(slotKind(slot, kFormat420v, 1920, 1080, kW, kH, true, whole) == (pass ? SlotKind::video : SlotKind::other));
    CHECK(slotKind(slot, kFormat420v, 3200, 2136, kW, kH, true, whole) == (pass ? SlotKind::video : SlotKind::other));
    // Both ranges work in a window or fullscreen.
    CHECK(slotKind(slot, kFormat420v, 1280, 720, kW, kH, true, window) == (pass ? SlotKind::video : SlotKind::other));
    CHECK(slotKind(slot, kFormat420v, 1280, 720, kW, kH, true, Rect{0, 0, 3200, 2000}) == (pass ? SlotKind::video : SlotKind::other));
    CHECK(slotKind(slot, kFormat420f, 1920, 1080, kW, kH, true, whole) == (pass ? SlotKind::video : SlotKind::other));
    CHECK(slotKind(slot, 'RGhA', 1920, 1080, kW, kH, true, whole) == (slot ? SlotKind::other : SlotKind::base));
  }
  std::puts("GopLayerRoles video: fullscreen and windowed 420v/420f take the video role, cursor and base unaffected");
}

constexpr YuvCapability kOn{true, false, true};

static void testCapability()
{
  // The keys of main: YUVSupport false, 420 unsupported, packed unsupported (NativeGopDisplay.cpp's literals).
  constexpr YuvCapability main{false, true, true};
  static_assert(yuvCapability(false) == main);
  static_assert(yuvCapability(true) == kOn);
  CHECK(slotKind(0, kFormatBGRA, 3600, 2403, kW, kH, true, whole) == SlotKind::base);
  CHECK(slotKind(0, kFormatBGRALossless, 2000, 1335, kW, kH, true, whole) == SlotKind::base);
  CHECK(slotKind(2, kFormat420v, 1920, 1080, kW, kH, true, {640, 528, 1920, 1080}) == SlotKind::video);
}

static void testSwap()
{
  // CA's swap 1952 shape: slot 0 cleared, '&BGA' desktop on slot 1, 420v on slot 2.
  int desktop, video, glyph;
  LayerRoles roles;
  SwapLayers in;
  in.mask = 0x7;
  in.surface[1] = &desktop;
  in.surface[2] = &video;
  SlotKind kinds[kLayers] = {SlotKind::none, SlotKind::base, SlotKind::video, SlotKind::none};
  auto out = roles.resolve(in, kinds);
  CHECK(roles.videoSlot() == 2 && roles.cursorSlot() == LayerRoles::kNoSlot);
  CHECK((out.mask & 1) && out.surface[0] == &desktop);   // the desktop is layer 0 whatever slot CA used
  CHECK((out.mask & 4) && out.surface[2] == &video && !(out.mask & 2));
  // The cursor on slot 1 beside it, and the video untouched in a later swap: the video's slot is not re-sent.
  SwapLayers cursorOnly;
  cursorOnly.mask = 2;
  cursorOnly.surface[1] = &glyph;
  SlotKind ck[kLayers] = {SlotKind::none, SlotKind::cursor, SlotKind::none, SlotKind::none};
  out = roles.resolve(cursorOnly, ck);
  CHECK(roles.cursorSlot() == 1 && roles.videoSlot() == 2 && (out.mask & 2) && !(out.mask & 4) && out.surface[1] == &glyph);
  // The video ends: CA clears slot 2.
  SwapLayers clear;
  clear.mask = 4;
  out = roles.resolve(clear, ck);
  CHECK(roles.videoSlot() == LayerRoles::kNoSlot && (out.mask & 4) && !out.surface[2]);
  // `other` never takes the video's place: a windowed 420v in slot 2 is pass-through only.
  SlotKind ok[kLayers] = {SlotKind::none, SlotKind::base, SlotKind::other, SlotKind::none};
  roles = LayerRoles();
  in.mask = 0x6;
  out = roles.resolve(in, ok);
  CHECK(roles.videoSlot() == LayerRoles::kNoSlot && (out.mask & 4));
  // Ready bits ride above the kind: a ready video slot keeps its role.
  roles = LayerRoles();
  roles.resolve(in, kinds, nullptr, 4);
  CHECK(roles.videoSlot() == 2 && roles.role(2) == SlotKind::video);
  static_assert(sizeof(LayerRoles) == 5, "the object stays 5 bytes");
  std::puts("GopLayerRoles video: the swap keeps the desktop on layer 0, the video on its pass-through slot, the cursor on 1");
}

// An application's full-screen frame on a part of the panel: the desktop while it is alone, behind any desktop otherwise.
static void testPlaced()
{
  const Rect all{0, 0, 1600, 1200}, middle{176, 0, 2848, 2136};
  for (uint32_t format : {kFormatBGRA, kFormatBGRALossless, kFormatL10R, kFormatW30R, kFormatW40A, kFormatL565, kFormatRGhA, uint32_t('&w4a')})
    CHECK((placementOf(format, 1600, 1200, all, middle, kW, kH) == Placement{176, 0, 2848, 2136}));
  CHECK(placementOf(kFormat420v, 1600, 1200, all, middle, kW, kH).empty());
  CHECK(placementOf(kFormatBGRA, 1600, 1200, {0, 0, 1600, 1199}, middle, kW, kH).empty());   // a crop
  CHECK(placementOf(kFormatBGRA, 1600, 1200, {1, 0, 1599, 1200}, middle, kW, kH).empty());
  CHECK(placementOf(kFormatBGRA, 1600, 1200, all, {400, 0, 2848, 2136}, kW, kH).empty());    // past the panel's edge
  CHECK(placementOf(kFormatBGRA, 1600, 1200, all, {-1, 0, 2848, 2136}, kW, kH).empty());
  CHECK(placementOf(kFormatBGRA, 1600, 1200, all, none, kW, kH).empty());

  const int frame = 0, frame2 = 0, desktop = 0, desktop2 = 0;
  const Placement at{176, 0, 2848, 2136};
  LayerRoles roles;
  Pipeline pipe;
  LayerChange change;
  SwapLayers in;
  const auto swap = [&](uint32_t mask, const void *zero, SlotKind kind0, const void *one, Placement placed = {}) {
    in = {};
    in.mask = mask;
    in.surface[0] = zero;
    in.surface[1] = one;
    in.placed = placed;
    const SlotKind kinds[kLayers] = {zero ? kind0 : SlotKind::none, one ? SlotKind::base : SlotKind::none};
    return pipe.swapJob(roles.resolve(in, kinds, &pipe.layers), false, 0, true, &change);
  };
  swap(1, &desktop, SlotKind::base, nullptr);
  Job job = swap(1, &frame, SlotKind::placed, nullptr, at);
  CHECK(job.kind == Job::kFull && job.frameAll && job.base == &frame && job.placed == at && !job.scaledWidth);
  job = swap(0, nullptr, SlotKind::none, nullptr);
  CHECK(pipe.layers.surface[0] == &frame && pipe.layers.placed == at);
  job = swap(1, &frame2, SlotKind::placed, nullptr, at);
  CHECK(job.base == &frame2 && job.placed == at);
  Job refresh;
  CHECK(pipe.forcedRefreshJob(&refresh) && refresh.placed == at);
  // A desktop on the slot beside it takes its place, and nothing of its geometry stays.
  job = swap(2, nullptr, SlotKind::none, &desktop2);
  CHECK(job.base == &desktop2 && job.placed.empty() && roles.baseSlot == 1);
  job = swap(1, &frame, SlotKind::placed, nullptr, at);
  CHECK(pipe.layers.surface[0] == &desktop2 && pipe.layers.placed.empty());
  // Back in one swap: the desktop's slot is cleared and the frame is part of it.
  job = swap(3, &frame, SlotKind::placed, nullptr, at);
  CHECK(job.base == &frame && job.placed == at && roles.baseSlot == 0);
  job = swap(1, &desktop, SlotKind::base, nullptr);
  CHECK(job.base == &desktop && job.placed.empty());
  std::puts("GopLayerRoles: a full-screen frame on a part of the panel is the desktop while no other is there");
}

static void testJobs()
{
  // The colour log moved to SwapState, leaving space for the cursor snapshots.
  static_assert(sizeof(Job) + sizeof(Busy) + sizeof(Pipeline) <= 184 + 32 + 2 * sizeof(ScanoutSource) + 80 + 16 * 9 * sizeof(uint64_t));
  int desktop, video, video2, glyph, desktop2;
  Pipeline pipe;
  LayerChange change;
  const auto swap = [](uint32_t mask, std::initializer_list<std::pair<unsigned, const void *>> surfaces) {
    SwapLayers s;
    s.mask = mask;
    for (auto [slot, surface] : surfaces) s.surface[slot] = surface;
    return s;
  };
  // Without the video role a slot-2 surface is pass-through and a swap with nothing else makes no job, as before.
  Job job = pipe.swapJob(swap(1, {{0, &desktop}}), false, 0, true, &change);
  CHECK(job.kind == Job::kFull && !job.video);
  job = pipe.swapJob(swap(4, {{2, &video}}), false, 0, true, &change);
  CHECK(job.kind == Job::kNone && !job.video && pipe.videoSlot == kLayers);
  job = pipe.swapJob(swap(4, {}), false, 0, true, &change);
  CHECK(job.kind == Job::kNone);
  // The video appears on slot 2 (an edge): its own job, nothing of the desktop to compose; the job names the video.
  job = pipe.swapJob(swap(4, {{2, &video}}), false, 0, true, &change, 2, true);
  CHECK(job.kind == Job::kFull && !job.frameAll && job.video && pipe.videoSlot == 2);
  // A new video frame: a job again; the same frame again changes nothing in it (no job).
  job = pipe.swapJob(swap(4, {{2, &video2}}), false, 0, true, &change, 2, false);
  CHECK(job.kind == Job::kFull && !job.frameAll && job.video);
  job = pipe.swapJob(swap(0, {}), false, 0, true, &change, 2, false);
  CHECK(job.kind == Job::kNone);
  // The cursor over the video stays a cursor job (the video flag only says the pipes are the video's); a desktop change is a full job.
  job = pipe.swapJob(swap(2, {{1, &glyph}}), false, 0, true, &change, 2, false);
  CHECK(job.kind == Job::kCursor && job.video);
  job = pipe.swapJob(swap(1, {{0, &desktop2}}), false, 0, true, &change, 2, false);
  CHECK(job.kind == Job::kFull && job.video);
  // The refresh countdown's jobs carry the flag too, so the copy thread can leave the video alone.
  Job refresh;
  pipe.refreshLeft = 3;
  CHECK(pipe.forcedRefreshJob(&refresh) && refresh.video && refresh.refresh);
  // The video ends (an edge): the whole desktop, no video in the job.
  job = pipe.swapJob(swap(4, {}), false, 0, true, &change, kLayers, true);
  CHECK(job.kind == Job::kFull && job.frameAll && !job.video && pipe.videoSlot == kLayers);
  // Ending together with a cursor change, or alone with the cursor job pending: still the whole desktop.
  Pipeline other;
  other.swapJob(swap(1, {{0, &desktop}}), false, 0, true, &change);
  other.swapJob(swap(4, {{2, &video}}), false, 0, true, &change, 2, true);
  job = other.swapJob(swap(6, {{1, &glyph}}), false, 0, true, &change, kLayers, true);
  CHECK(job.kind == Job::kFull && job.frameAll && !job.video);
  // Merging keeps the newer job's video flag.
  Job older, newer;
  older.video = true;
  older.underlay.surface = &video;
  older.underlay.seed = 7;
  CHECK(!mergeJobs(older, newer).video && mergeJobs(newer, older).video);
  newer.video = true;
  newer.underlay.surface = &video2;
  newer.underlay.seed = 8;
  const auto merged = mergeJobs(older, newer);
  CHECK(merged.underlay.surface == &video2 && merged.underlay.seed == 8);
  Busy busy{};
  busy.serial = 5;
  busy.video = &video;
  change = {};
  change.released[2] = &video;
  CHECK(readsReleased(busy, change));
  busy.video = &video2;
  CHECK(!readsReleased(busy, change));
  std::puts("GopCompose video: a video frame and the video's start and end are jobs, the end composes the whole desktop");
}

int main()
{
  testPlaced();
  testJobs();
  testKinds();
  testCapability();
  testSwap();
  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::puts("gop_video_role_host: all passed");
  return 0;
}
