// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Adapted from drivers/soc/video/tests/enc_host.cpp and tests/vt_enc_host.cpp (UPSTREAM-full-session-1227).
#include <cstdio>
#include <vector>
#include "VideoBringup.h"
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %d %s\n", __LINE__, #x); std::abort(); } } while (0)
#include "VideoEncodePeer.h"
using namespace encfixture;
using namespace pianovideo;

static bool scratch(uint32_t w, uint32_t h, uint32_t codec, bool ten, uint32_t rc)
{
  Peer peer;
  session::Layout layout;
  EncodeSelfTest<Peer> tx(peer, layout);
  tx.streaming = peer.streaming = true;
  auto &g = tx.g;
  auto &s = tx.set;
  s.codec = codec;
  s.tenBit = ten;
  s.rc = rc;
  const bool hevc = codec == CodecEncodeHevc;
  s.profile = hevc ? (ten ? HevcMain10 : HevcMain) : AvcHigh;
  s.level = hevc ? LevelHevc50 : AvcLevel52;
  CHECK(g.configure(w, h, codec, rc, ten) && buildLayout(layout, g));
  peer.bind(g, layout, nullptr, peer.mem);
  CHECK(!tx.startSession());
  bool pipe = false, stage = false, stride = false, tier = !hevc, depth = false;
  for (const auto &p : peer.sent) {
    if (p.type == 0x0300010b) pipe = p.port == PortNone && p.v0 == 4;
    if (p.type == 0x03000109) tier = p.port == PortBitstream && !p.v0;
    if (p.type == 0x0300010f) depth = true;
    if (p.type == PropStage) stage = p.v0 == (rc == RcVbrCfr ? Stage2 : Stage1);
    if (p.type == PropStride) stride = p.v0 == (w << 16 | g.scanlines) && p.v1 == (w << 16 | g.uvScanlines);
  }
  const unsigned inputs = ten && w > 1920 ? 2 : 4;
  bool ok = pipe && stage && stride && tier && !depth && layout.arenaBytes() && tx.r.ftb == 4;
  for (unsigned i = 0; i < 4; ++i) {
    ok &= bool(layout.find(BufRaw, i)) == (i < inputs);
    ok &= layout.find(BufBitstream, i)->capacity == g.bitstreamBytes;
  }
  for (unsigned i = 0; i < layout.used; ++i) {
    const auto &b = layout.buf[i];
    CHECK(!(b.off & 16383) && !layout.mapped((b.off + align(b.capacity, 16384)) / 4096));
  }
  if (ten && w == 1920)
    ok &= g.bitstreamBytes == 1961984 && g.internal.nonComv == 353792 && g.internal.line == 998144 && g.internal.dpb == 16879616;
  if (ten && w == 3840)
    ok &= g.bitstreamBytes == 7835648 && g.internal.nonComv == 551168 && g.internal.line == 1448448 && g.internal.dpb == 67407872;
  if (w > 1920 && rc == RcCq) ok &= g.internal.bin == binSize(g.codedWidth, g.codedHeight, rc, Stage1, kLcu(codec));
  std::printf("%s %ux%u %s rc%u LINE=%u NON_COMV=%u DPB=%u BS=%u arena=%u MiB\n", ok ? "PASS" : "FAIL", w, h,
              ten ? "Main10" : hevc ? "HEVC" : "AVC", rc, g.internal.line, g.internal.nonComv, g.internal.dpb,
              g.bitstreamBytes, layout.arenaBytes() >> 20);
  CHECK(!tx.shutdown() && tx.r.closed);
  return ok;
}

int main()
{
  unsigned passed = scratch(1920,1080,CodecEncodeHevc,true,RcVbrCfr) + scratch(3840,2160,CodecEncodeHevc,true,RcVbrCfr);
  for (uint32_t rc : {RcVbrCfr, RcCbrCfr, RcCq}) {
    passed += scratch(4096,2160,CodecEncodeAvc,false,rc);
    passed += scratch(4096,2160,CodecEncodeHevc,false,rc);
    passed += scratch(4096,2160,CodecEncodeHevc,true,rc);
  }
  std::printf("HFI geometry %u/11\n", passed);
  return passed != 11;
}
