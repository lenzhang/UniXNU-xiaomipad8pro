// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I .. -I ../../PianoDpu gop_video_role_host.cpp -o /tmp/gop_video_role_host
// The fullscreen-video role (piano-dpu-yuv, docs/drivers/dpu.md "YUV base plane, increment 2"): classification, the capability keys with
// the switch off (the values main always published) and on, the unshowable fallback, and the role-form swap.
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
  // Switch off: slotKind is the 6-argument function, whatever the format or destination.
  for (unsigned slot = 0; slot < kLayers; ++slot) {
    CHECK(slotKind(slot, kFormat420v, 1920, 1080, kW, kH, false, whole) == slotKind(slot, kFormat420v, 1920, 1080, kW, kH));
    CHECK(slotKind(slot, kFormat420v, 1920, 1080, kW, kH, false, whole) == SlotKind::other);
    CHECK(slotKind(slot, kFormatBGRALossless, kW, kH, kW, kH, false, whole) == SlotKind::base);
    CHECK(slotKind(slot, kFormatBGRA, 64, 64, kW, kH, false, none) == SlotKind::cursor);
  }
  // Switch on: base and cursor are unaffected (any destination), a fullscreen 420v in a pass-through slot is the video.
  for (unsigned slot = 0; slot < kLayers; ++slot) {
    CHECK(slotKind(slot, kFormatBGRALossless, kW, kH, kW, kH, true, whole) == SlotKind::base);
    CHECK(slotKind(slot, kFormatBGRA, kW, kH, kW, kH, true, window) == SlotKind::base);
    CHECK(slotKind(slot, kFormatBGRA, 128, 128, kW, kH, true, window) == SlotKind::cursor);
    CHECK(slotKind(slot, kFormatBGRA, 128, 128, kW, kH, true, whole) == SlotKind::cursor);   // never collides with the cursor role
    const bool pass = slot >= kFirstPassThroughSlot;
    CHECK(slotKind(slot, kFormat420v, 1920, 1080, kW, kH, true, whole) == (pass ? SlotKind::video : SlotKind::other));
    CHECK(slotKind(slot, kFormat420v, 3200, 2136, kW, kH, true, whole) == (pass ? SlotKind::video : SlotKind::other));
    // windowed, 420f and everything else stay `other`
    CHECK(slotKind(slot, kFormat420v, 1280, 720, kW, kH, true, window) == SlotKind::other);
    CHECK(slotKind(slot, kFormat420v, 1280, 720, kW, kH, true, Rect{0, 0, 3200, 2000}) == SlotKind::other);
    CHECK(slotKind(slot, kFormat420f, 1920, 1080, kW, kH, true, whole) == SlotKind::other);
    CHECK(slotKind(slot, 'RGhA', 1920, 1080, kW, kH, true, whole) == SlotKind::other);
  }
  CHECK(videoUnshowable(SlotKind::other, kFormat420v) && videoUnshowable(SlotKind::other, kFormat420f));
  CHECK(!videoUnshowable(SlotKind::video, kFormat420v) && !videoUnshowable(SlotKind::other, kFormatBGRA) &&
        !videoUnshowable(SlotKind::base, kFormat420v));
  std::puts("GopLayerRoles video: fullscreen 420v is the video role, windowed/420f/low slots stay other, cursor and base unaffected");
}

constexpr YuvCapability kOn{true, false, true};

static void testCapability()
{
  // The keys of main: YUVSupport false, 420 unsupported, packed unsupported (NativeGopDisplay.cpp's literals).
  constexpr YuvCapability main{false, true, true};
  static_assert(yuvCapability(false) == main);
  static_assert(yuvCapability(true) == kOn);
  YuvState off;   // the default: switch 0
  CHECK(!off.live() && off.capability() == main && !off.withdrawn());
  // With the switch off nothing ever changes the keys, however many 420v show up.
  for (int i = 0; i < 5; ++i) CHECK(!off.noteUnshowable());
  CHECK(off.capability() == main && off.withdrawals() == 0 && off.unshowable() == 5);
  YuvState on(true);
  CHECK(on.live() && on.capability() == kOn);
  // The first unshowable 420v withdraws the capability (the keys go back to main's), once; the role stays on.
  CHECK(on.noteUnshowable() && on.withdrawn() && on.withdrawals() == 1 && on.capability() == main && on.live());
  CHECK(!on.noteUnshowable() && on.withdrawals() == 1 && on.unshowable() == 2);
  // The sysctl: a new decision. 1 re-enables after a withdrawal, 0 turns it off; an unchanged value changes no keys.
  CHECK(on.set(true) && on.capability() == kOn && !on.withdrawn());
  CHECK(!on.set(true));
  CHECK(on.set(false) && on.capability() == main && !on.live());
  CHECK(!on.set(false));
  CHECK(off.set(true) && off.capability() == kOn);

  // Compiled default contract (QuickTime windowed 420v regression): QuartzCore 27.3 AppleDisplay::update_display_limits()
  // reads IOMFBYUVSupportKey / IOMFBYUV420UnSupported once in AppleDisplay::AppleDisplay and never re-reads IORegistry on
  // runtime setProperty(), while detaching every 1:1 unscaled windowed '420v' movie when latched support is true and punching
  // (0, 0, 0, 0) into '&BGA'. Until two-plane windowed '420v' hardware underlay exists, the compiled default must stay 0 so
  // default boot answers {false, true, true} truthfully and CA composites windowed '420v' into '&BGA'.
  CHECK(kPianoDpuYuvDefault == 0 && !pianoDpuYuvEnabled(kPianoDpuYuvDefault));
  YuvState bootDefault(pianoDpuYuvEnabled(kPianoDpuYuvDefault));
  const YuvCapability bootKeys = bootDefault.capability();
  CHECK(!bootDefault.live() && bootKeys == main);
  const bool caLatched420vDetach = bootKeys.support && !bootKeys.unsupported420;
  constexpr Rect qt1080pWindow{640, 528, 1920, 1080};
  const SlotKind detachedWindowKind =
      slotKind(2, kFormat420v, 1920, 1080, kW, kH, bootDefault.live(), qt1080pWindow);
  CHECK(videoUnshowable(detachedWindowKind, kFormat420v));
  CHECK(!caLatched420vDetach);   // CA never detaches an unshowable windowed 420v on default boot
  std::puts("GopLayerRoles video: switch 0 keys equal main's, compiled default keeps 420v in CA's composed base, sysctl re-decides");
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

static void testJobs()
{
  // The job and pipeline objects keep their sizes (the display class is at its allocation limit).
  static_assert(sizeof(Job) == 184 && sizeof(Pipeline) == 80, "Job and Pipeline keep their sizes");
  int desktop, video, video2, glyph, desktop2;
  Pipeline pipe;
  LayerChange change;
  const auto swap = [](uint32_t mask, std::initializer_list<std::pair<unsigned, const void *>> surfaces) {
    SwapLayers s;
    s.mask = mask;
    for (auto [slot, surface] : surfaces) s.surface[slot] = surface;
    return s;
  };
  // Without the video role (switch 0) a slot-2 surface is pass-through and a swap with nothing else makes no job, as before.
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
  CHECK(!mergeJobs(older, newer).video && mergeJobs(newer, older).video);
  std::puts("GopCompose video: a video frame and the video's start and end are jobs, the end composes the whole desktop, switch 0 changes none");
}

int main()
{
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
