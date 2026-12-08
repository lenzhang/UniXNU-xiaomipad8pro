// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I .. -I ../../PianoDpu gop_video_role_host.cpp -o /tmp/gop_video_role_host
// The fullscreen-video role (piano-dpu-yuv, docs/drivers/dpu.md "YUV base plane, increment 2"): classification, the capability keys with
// the switch off (the values main always published) and on, the unshowable fallback, and the role-form swap.
#include "GopLayerRoles.h"
#include <cstdio>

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
  std::puts("GopLayerRoles video: switch 0 keys equal main's, unshowable 420v withdraws the capability once, sysctl re-decides");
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

int main()
{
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
