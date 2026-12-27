// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// VP9 admission: the vpcC records, the level table, the envelope and the bounded
// byte-0 sample walk. c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../vt vp9_host.cpp -o /tmp/vp9_host && /tmp/vp9_host
#include <cstdio>
#include <initializer_list>
#include <utility>
#include "vt/PianoVideoVTWire.h"
#include "vt/PianoVideoVTContract.h"
using namespace pianovideo;
using vtwire::cc;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %u: %s\n", __LINE__, #x); ++failures; } } while (0)
static codec::Config admitted(uint32_t profile, uint32_t levelByte, uint32_t depth, uint32_t width, uint32_t height) {
  codec::Config c;
  const uint8_t vpcC[20] = {1, uint8_t(profile), uint8_t(levelByte), uint8_t(depth), 0, 1, 6, 6, 0, 0};
  CHECK(codec::parseVp9(vpcC, sizeof vpcC, c));
  c.vp9.width = width; c.vp9.height = height; c.s.width = c.s.codedWidth = width; c.s.height = c.s.codedHeight = height;
  CHECK(c.valid());
  return c;
}
int main() {
  // The vpcC records: v1 is 20 bytes, v0 is 12, nothing else is admitted.
  codec::Config c;
  const uint8_t v1[20] = {1, 0, 21, 8, 0, 1, 6, 6, 0, 0};
  const uint8_t v0[12] = {0, 0, 21, 8, 0, 1, 6, 6};
  CHECK(codec::parseVp9(v1, sizeof v1, c) && c.vp9.profile == 0 && c.vp9.levelByte == 21 && c.vp9.bitDepth == 8);
  CHECK(codec::parseVp9(v0, sizeof v0, c) && c.vp9.profile == 0 && c.vp9.bitDepth == 8);
  for (uint32_t n : {0u, 11u, 13u, 19u, 21u, 24u, 40u}) {
    uint8_t bad[40] = {};
    memcpy(bad, v1, n < sizeof v1 ? n : sizeof v1);
    CHECK(!codec::parseVp9(bad, n, c));
  }
  { uint8_t bad[20] = {2, 0, 21, 8, 0, 0, 0, 0, 0, 0}; CHECK(!codec::parseVp9(bad, sizeof bad, c)); }   // wrong version
  { uint8_t bad[12] = {1, 0, 21, 8, 0, 0, 0, 0}; CHECK(!codec::parseVp9(bad, sizeof bad, c)); }         // v1 shape in 12 bytes
  // The admission table: profile 0 8-bit then profile 2 10-bit, unpacked records.
  struct V { uint32_t profile, level, depth, sub; bool ok; };
  const V table[] = {
    {0, 21, 8, 0x00, true}, {0, 0, 8, 0x00, true},    // level 0 (unspecified) admitted
    {2, 41, 10, 0x00, true}, {2, 0, 10, 0x00, true},
    {0, 10, 8, 0x00, true}, {0, 50, 8, 0x00, true},
    {1, 21, 8, 0x00, false}, {3, 21, 8, 0x00, false}, // profiles 1/3 refused
    {0, 21, 12, 0x00, false}, {0, 21, 10, 0x00, false}, {2, 41, 8, 0x00, false},   // wrong depths
    {0, 21, 8, 0x01, false},                          // reserved byte in unpacked record
    {0, 21, 8, 0x02, false}, {0, 21, 8, 0x04, false}, {0, 21, 8, 0x06, false},     // 4:2:2/4:4:4
    {0, 51, 8, 0x00, true}, {0, 52, 8, 0x00, true}, {0, 62, 8, 0x00, true}, {0, 99, 8, 0x00, true},  // syntax includes levels declined at admission; an undefined byte is unspecified
  };
  for (const V &v : table) {
    const uint8_t rec[20] = {1, uint8_t(v.profile), uint8_t(v.level), uint8_t(v.depth), uint8_t(v.sub), 0, 0, 0, 0, 0};
    CHECK(codec::parseVp9(rec, sizeof rec, c) == v.ok);
  }
  for (bool ten : {false, true}) {
    uint8_t packed[12] = {1, 0, 0, 0, uint8_t(ten ? 2 : 0), 51, uint8_t(ten ? 0xa3 : 0x83), 1, 1, 1, 0, 0};
    CHECK(codec::parseVp9(packed, sizeof packed, c) && c.pixelFormat() == cc(ten ? "xf20" : "420f"));
    CHECK(c.vp9.pixelFormat() == c.pixelFormat());
    packed[6] += 2; // 4:2:2 cannot occupy this 4:2:0 layout
    CHECK(!codec::parseVp9(packed, sizeof packed, c));
  }
  // FFmpeg/IINA write AV_LEVEL_UNKNOWN (-99 = 157) into the vpcC level byte, some writers 0xFF: an unspecified level, not a bad record.
  for (uint32_t unknown : {157u, 0xFFu, 9u, 63u, 22u, 53u}) {
    const uint8_t ff[12] = {1, 0, 0, 0, 0, uint8_t(unknown), 0x82, 1, 1, 1, 0, 0};   // FullBox v1, profile 0, 8-bit 4:2:0
    codec::Config u, z;
    const uint8_t zero[12] = {1, 0, 0, 0, 0, 0, 0x82, 1, 1, 1, 0, 0};
    CHECK(vp9::parseVpcC(ff, sizeof ff, u.vp9) && u.vp9.levelByte == 0 && u.vp9.profile == 0 && u.vp9.bitDepth == 8);
    CHECK(vp9::parseVpcC(zero, sizeof zero, z.vp9) && z.vp9.levelByte == 0);
    for (auto [w, h] : {std::pair<uint32_t, uint32_t>{1920u, 1080u}, {3840u, 2160u}}) {
      u.vp9.width = z.vp9.width = w; u.vp9.height = z.vp9.height = h;
      CHECK(u.vp9.hfiLevel() == z.vp9.hfiLevel());
      CHECK(u.vp9.same(z.vp9) && z.vp9.same(u.vp9));   // format-change detection does not flap
    }
    CHECK(u.vp9.hfiLevel() == 9);   // 3840x2160 picks the L5.1 envelope like level 0
    u.vp9.width = 1920; u.vp9.height = 1080; CHECK(u.vp9.hfiLevel() == 0);
    CHECK(codec::parseVp9(ff, sizeof ff, c) && c.vp9.levelByte == 0 && c.s.level == 0);
    const uint8_t v20[20] = {1, 0, uint8_t(unknown), 8, 0, 0, 0, 0, 0, 0};
    CHECK(codec::parseVp9(v20, sizeof v20, c) && c.vp9.levelByte == 0);   // the unpacked record too
    { uint8_t bad[12]; memcpy(bad, ff, sizeof bad); bad[4] = 1; CHECK(!vp9::parseVpcC(bad, sizeof bad, u.vp9)); }          // profile 1
    { uint8_t bad[12]; memcpy(bad, ff, sizeof bad); bad[6] = 0xc2; CHECK(!vp9::parseVpcC(bad, sizeof bad, u.vp9)); }       // 12-bit
    { uint8_t bad[12]; memcpy(bad, ff, sizeof bad); bad[1] = 1; CHECK(vp9::parseVpcC(bad, sizeof bad, u.vp9)); }           // FullBox flags say nothing of the picture
  }
  for (uint32_t level : {10u, 31u, 51u, 62u}) {   // defined levels are unchanged
    const uint8_t rec[12] = {1, 0, 0, 0, 0, uint8_t(level), 0x82, 1, 1, 1, 0, 0};
    CHECK(vp9::parseVpcC(rec, sizeof rec, c.vp9) && c.vp9.levelByte == level);
  }
  { codec::Config l0 = admitted(0, 0, 8, 1280, 720), l157 = admitted(0, 157, 8, 1280, 720); CHECK(l0.same(l157) && l157.same(l0)); }
  { uint8_t init[20] = {1, 0, 21, 8, 0, 0, 0, 0, 0, 4}; CHECK(!codec::parseVp9(init, sizeof init, c)); }   // codecInit
  // The level table: the nine defined bytes map to the V4L2 menu index; 0 maps to 0.
  for (auto [byte, index] : {std::pair<uint32_t, uint32_t>{10u, 0u}, {11u, 1u}, {20u, 2u}, {21u, 3u}, {30u, 4u}, {31u, 5u}, {40u, 6u}, {41u, 7u}, {50u, 8u}, {0u, 0u}}) {
    const uint8_t rec[20] = {1, 0, uint8_t(byte), 8, 0, 0, 0, 0, 0, 0};
    CHECK(codec::parseVp9(rec, sizeof rec, c) && c.vp9.hfiLevel() == index);
  }
  // The envelope is the core's: even sizes from 96x96 to 139264 macroblocks (PianoVideoCaps.h).
  CHECK(codec::nativeAdmitted(admitted(0, 21, 8, 1280, 720)));
  CHECK(codec::nativeAdmitted(admitted(0, 21, 8, 1920, 1080)));
  CHECK(codec::nativeAdmitted(admitted(0, 0, 8, 96, 96)));
  CHECK(codec::nativeAdmitted(admitted(2, 41, 10, 1920, 1080)));
  for (auto [w, h] : {std::pair<uint32_t, uint32_t>{1921u, 1080u}, {1920u, 1081u}, {95u, 720u}, {1280u, 95u}, {8194u, 720u}, {8192u, 4354u}})
    CHECK(!codec::nativeAdmitted(admitted(0, 21, 8, w, h)));
  // same() covers every admitted field; format/pixel-format follow the depth.
  const codec::Config a = admitted(0, 21, 8, 1280, 720), b = admitted(0, 21, 8, 1280, 720);
  CHECK(a.same(b) && a.format() == cc("vp09") && a.pixelFormat() == cc("420v") && a.parameterBytes() == 0);
  const codec::Config t = admitted(2, 41, 10, 1920, 1080);
  CHECK(!a.same(t) && t.pixelFormat() == cc("x420") && t.hfiProfile() == 2 && t.hfiLevel() == 7);
  CHECK(a.hfiProfile() == 0);
  { codec::Config d = a; d.vp9.levelByte = 20; CHECK(!a.same(d)); }
  { codec::Config d = a; d.vp9.chromaSubsampling = 1; CHECK(!a.same(d)); }
  unsigned matrix = 0;
  for (bool wide : {false,true}) for (unsigned profile : {0u,2u})
    for (auto [w,h] : {std::pair{1920u,1080u},{3840u,2160u},{4096u,2160u},{7680u,4320u}})
      for (auto [num,den] : {std::pair{0u,0u},{30u,1u},{60000u,1001u},{60u,1u},{60001u,1000u},{120u,1u}}) {
        using A = codec::Admission;
        const auto stream = admitted(profile,w==1920?41:51,profile?10:8,w,h);
        codec::Rate rate;
        rate.add(num,den,"matrix");
        // Neither the declared level nor the declared clock refuses a picture the core holds.
        CHECK(codec::vp9Admission(stream.vp9,wide,rate)==(w==1920 ? A::Narrow : A::Wide));
        CHECK(codec::nativeAdmitted(stream,wide));
        ++matrix;
      }
  codec::Rate sixty;
  sixty.add(60,1,"matrix");
  CHECK(codec::vp9Admission(admitted(0,50,8,3840,2160).vp9,true,sixty)==codec::Admission::Wide);
  // The level is advisory: one below the picture's, and one above the firmware's menu (6.0), are taken.
  CHECK(codec::nativeAdmitted(admitted(0,41,8,3840,2160),true));
  CHECK(codec::vp9Admission(admitted(0,52,8,3840,2160).vp9,true,sixty)==codec::Admission::Wide);
  CHECK(codec::vp9Admission(admitted(0,61,8,3840,2160).vp9,true,sixty)==codec::Admission::Wide);
  CHECK(!codec::nativeAdmitted(admitted(0,51,8,4095,2160),true));
  CHECK(codec::nativeAdmitted(admitted(0,51,8,4096,4352),true) && codec::nativeAdmitted(admitted(0,51,8,2160,3840),true));
  for (unsigned placeholder : {0u,10u}) {
    const auto webm=admitted(0,placeholder,8,3840,2160);
    CHECK(codec::nativeAdmitted(webm,true) && webm.hfiLevel()==9);
  }
  for (unsigned w : {3840u,4096u}) {
    session::Layout slots;
    CHECK(slots.initVp9(w,2176,8));
    const auto &g = slots.vp9Geometry;
    const bool dci=w==4096;
    CHECK(g.bin==(dci?53477376u:50135040u) && g.line==(dci?969472u:938240u));
    CHECK(g.dpb==(dci?13426688u:12591104u) && g.raw==(dci?13369344u:12533760u));
    CHECK(slots.arenaBytes()==(dci?417333248u:392167424u) && slots.dpbCount==16 && slots.rawCount==4);   // sixteen DPB, four linear RAW
    native::Layout out;
    out.codec=cc("vp09"); out.width=out.codedWidth=w; out.height=2160; out.codedHeight=2176;
    out.bytes=g.raw; out.stride=g.stride; out.scanlines=g.scanlines; out.uvOffset=g.uvOffset;
    CHECK(vtcontract::layout(out,g.raw));
    CHECK(!vtcontract::layout(out,g.raw-1));
    out.bitdepth=10; out.format=cc("x420");
    CHECK(!vtcontract::layout(out,g.raw)); // reusing an 8-bit allocation is unsafe
    session::Layout ten;
    CHECK(ten.initVp9(w,2176,10));
    const auto &t = ten.vp9Geometry;
    out.bytes=t.raw; out.stride=t.stride; out.scanlines=t.scanlines; out.uvOffset=t.uvOffset;
    CHECK(vtcontract::layout(out,t.raw) && !vtcontract::layout(out,t.raw-1));
  }
  std::printf("VP9 admission matrix: %u rows, 2 wide layouts passed through VT output checks\n",matrix);
  // Published key/inter frame prefixes and the one-byte show-existing header.
  const codec::Config cfg = admitted(0, 21, 8, 1280, 720);
  const uint8_t key[8] = {0x82, 0x49, 0x83, 0x42, 4, 5, 6, 7}, inter[8] = {0x86, 1, 2, 3, 4, 5, 6, 7};
  const uint8_t show[8] = {0x88, 1, 2, 3, 4, 5, 6, 7};
  codec::Picture pic;
  CHECK(codec::accessUnit(key, sizeof key, cfg, &pic) && pic.idr && !pic.showExisting && pic.reference);
  CHECK(!codec::accessUnit(key, sizeof key, cfg, &pic, 4));   // above the cap
  CHECK(!codec::accessUnit(key, 3, cfg, &pic));               // the four-byte floor
  { uint8_t bad[8]; memcpy(bad, key, sizeof bad); bad[2] ^= 1; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // a key frame without its sync code
  CHECK(codec::accessUnit(inter, sizeof inter, cfg, &pic) && !pic.idr && !pic.showExisting);
  CHECK(codec::accessUnit(show, sizeof show, cfg, &pic) && pic.showExisting && !pic.idr);
  { uint8_t again = 0x8f; CHECK(codec::accessUnit(&again, 1, cfg, &pic) && pic.showExisting && !pic.decodeFrames); }
  { uint8_t bad[8] = {0xc0, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // marker 3
  { uint8_t bad[8] = {0x40, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // marker 1
  { uint8_t bad[8] = {0xa0, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // profile 1 vs vpcC 0
  { uint8_t hidden[8] = {0x84, 0, 0, 0}; CHECK(codec::accessUnit(hidden, sizeof hidden, cfg, &pic) && !pic.showExisting && !pic.idr); }
  // A superframe is one sample: the first frame's header decides, the marker bytes never split.
  const uint8_t super[12] = {0x80,0x49,0x83,0x42, 0x86,7,7,7, 0xc1,4,4,0xc1};
  CHECK(codec::accessUnit(super, sizeof super, cfg, &pic) && pic.idr && pic.decodeFrames==2);
  CHECK(codec::normalized(key, sizeof key, cfg, &pic));
  uint8_t out[16];
  CHECK(codec::normalize(super,sizeof super,out,sizeof out,cfg,true)==sizeof super && !memcmp(super,out,sizeof super));
  for (unsigned index : {4u,8u,9u,10u}) {   // a hidden index that does not add up is no index: one frame
    uint8_t bad[sizeof super]; memcpy(bad,super,sizeof super); bad[index]=0xff;
    CHECK(index==4 ? !codec::accessUnit(bad,sizeof bad,cfg,&pic) : codec::accessUnit(bad,sizeof bad,cfg,&pic) && pic.idr && pic.decodeFrames==1);
  }
  CHECK(codec::normalize(key, sizeof key, out, sizeof out, cfg, true) == sizeof key && !memcmp(out, key, sizeof key));
  CHECK(!codec::normalize(key, sizeof key, out, 4, cfg, true));
  const codec::Config cfg2 = admitted(2, 41, 10, 1920, 1080);
  CHECK(codec::accessUnit(key, sizeof key, cfg2, &pic));      // the firmware compares a frame's profile with the session's
  const uint8_t key10[8] = {0x92, 0x49, 0x83, 0x42, 4, 5, 6, 7};       // profile high bit: 2
  CHECK(codec::accessUnit(key10, sizeof key10, cfg2, &pic) && pic.idr);
  std::printf("vp9 admission: %s (%u failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
