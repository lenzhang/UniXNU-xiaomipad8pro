// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Adapted from drivers/soc/video/tests/vt_enc_host{,_session}.cpp (UPSTREAM-full-session-1227).
#define main original_vt_encode_host_main
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#include "vt_encode_host.cpp"
#pragma clang diagnostic pop
#undef main

namespace {
constexpr Uuid second{9};

int attributesAck(Harness &h, const Uuid &uuid, uint64_t id, int error = 0)
{
  auto ack = messageBytes(cc("Epba"), FlagGuestReply, uuid, id);
  word(ack, cc(",err"), cc("=s32"), error);
  return h.send(ack);
}

uint64_t beginPool(Harness &h, const Uuid &uuid, uint32_t w, uint32_t height)
{
  auto start = h.request(cc("esta"), uuid);
  Bytes size(8);
  put32(size.data(), w);
  put32(size.data()+4, height);
  parameter(start, cc(",vdi"), cc("=wxh"), size);
  assert(!h.send(start));
  Message m;
  const auto wire = h.receive();
  assert(m.read(wire) && m.uuid == uuid);
  if (m.h.type != cc("Epba")) return 0;
  const auto plist = m.get(cc(",pba"), cc("=pls"));
  assert(plist);
  const e2host::PlistView p(*plist);
  auto align = p.key(p.top, "BytesPerRowAlignment");
  if (!align || p.integer(*align) != 16 || p.key(p.top, "PlaneAlignment") ||
      p.key(p.top, "ExtendedPixelsBottom") || m.h.flags != FlagHostRequest || !m.h.request) return 0;
  h.empty();
  return m.h.request;
}

uint64_t picture(Harness &h, const Uuid &uuid, int token)
{
  assert(!h.send(h.frame(Pts, uuid, token), SurfaceID));
  h.expect(cc("efrm"), 0);
  Message m;
  e2host::FragmentReader reader;
  do {
    const auto b = h.receive();
    assert(m.read(b) && m.h.type == cc("Eemt") && m.uuid == uuid && reader.receive(b, uuid));
  } while (m.h.flags != FlagHostRequest);
  assert(reader.frame.token == token && !reader.sample.empty());
  return m.h.request;
}

bool concurrent(bool reverse)
{
  Harness h;
  const Uuid ids[]{SessionID, second};
  uint64_t pool[2];
  for (unsigned i = 0; i < 2; ++i) {
    auto create = h.request(cc("+enc"), ids[i]);
    word(create, cc(",cod"), cc("=s32"), cc("avc1"));
    word(create, cc(",ver"), cc("=u32"), 6);
    assert(!h.send(create));
    h.expect(cc("+enc"), 0);
    pool[i] = beginPool(h, ids[i], 1920, 1080);
    if (!pool[i]) return false;
  }
  assert(pool[0] != pool[1] && attributesAck(h, ids[0], pool[1]));
  for (unsigned i : {1u, 0u}) {
    assert(!attributesAck(h, ids[i], pool[i]));
    h.expect(cc("esta"), 0, 2 + 2 * i);
    assert(attributesAck(h, ids[i], pool[i]));
    assert(!h.send(h.request(cc("epfr"), ids[i])));
    h.expect(cc("epfr"), 0);
  }
  assert(iris.slots.live() == 2);
  const uint64_t out[]{picture(h, ids[0], 11), picture(h, ids[1], 22)};
  assert(out[0] != out[1] && h.ack(out[0], ids[1]) && h.ack(out[1], ids[0]));
  const auto close = [&](unsigned i) {
    assert(!h.send(h.request(cc("einv"), ids[i])));
    h.expect(cc("einv"), 0);
    assert(!h.send(messageBytes(cc("-enc"), 0, ids[i], 0)));
  };
  assert(!h.ack(out[reverse], ids[reverse]));
  close(reverse);
  assert(iris.slots.live() == 1);
  assert(!h.ack(out[!reverse], ids[!reverse]));
  assert(!h.ack(picture(h, ids[!reverse], 33), ids[!reverse]));
  close(!reverse);
  h.close();
  return !iris.slots.live();
}

bool negotiate(uint32_t codec, uint32_t w, uint32_t height, bool ten, uint32_t fps, uint32_t level)
{
  Harness h;
  bool hevc = codec == cc("hvc1");
  assert(!h.send(h.createRequest(codec, hevc ? vtencode::HevcHostID : vtencode::HostID)));
  h.expect(cc("+enc"), 0);
  if (ten) {
    assert(!h.send(setValue(h, "ProfileLevel", [](Plist &p) { return p.string("HEVC_Main10_AutoLevel"); })));
    h.expect(cc("eset"), 0);
  }
  auto pool = beginPool(h, SessionID, w, height);
  if (!pool) return false;
  assert(!attributesAck(h, SessionID, pool, vtencode::Parameter));
  h.expect(cc("esta"), vtencode::Parameter);
  assert(!iris.slots.live());
  const auto next = beginPool(h, SessionID, w, height);
  assert(next && next != pool && attributesAck(h, SessionID, pool));
  assert(!attributesAck(h, SessionID, next));
  h.expect(cc("esta"), 0);
  assert(!h.send(setNumber(h, "ExpectedFrameRate", fps)));
  h.expect(cc("eset"), 0);
  h.control(cc("epfr"), 0);
  assert(iris.preparedSettings.tenBit == ten && iris.preparedSettings.level == level &&
         iris.preparedSettings.fps == fps && iris.preparedGeometry.width == w);
  h.control(cc("einv"), 0);
  h.waitWorker();
  return true;
}

bool padded(uint32_t w, uint32_t h, bool src10, bool dst10)
{
  using namespace pianovideo;
  vtcontract::Surface view{};
  const uint32_t pw = w + 64, ph = h + 16;
  const uint32_t pitch = pw * (src10 ? 2 : 1);
  view.id = SurfaceID;
  view.format = src10 ? enc::kX420 : enc::k420v;
  view.planes = 2;
  view.plane[0] = {pw,ph,512,pitch,0};
  view.plane[1] = {pw/2,ph/2,512 + pitch*ph,pitch,0};
  view.size = 512 + pitch*ph*3/2;
  Bytes pixels(view.size, 0xca);
  view.base = uintptr_t(pixels.data());
  auto valid = [&] { return vtcontract::encoderSurface(view, SurfaceID, w, h, dst10); };
  if (!valid()) return false;
  encoder::EncoderSession s{};
  assert(s.geometry.configure(w,h,enc::CodecEncodeHevc,enc::RcVbrCfr,dst10));
  const auto &g = s.geometry;
  Bytes raw(g.rawBytes + 1, 0xcd);
  s.raw = raw.data();
  for (unsigned i = 0; i < 2; ++i)
    for (unsigned y = 0; y < (h >> i); ++y)
      memset(pixels.data() + view.plane[i].offset + y*pitch, 17 + i + y, w * (src10 ? 2 : 1));
  assert(s.stageSource(view, pixels.data()) && raw.back() == 0xcd);
  for (unsigned i = 0; i < 2; ++i) {
    auto *base = raw.data() + (i ? g.uvOffset : 0);
    for (unsigned y = 0; y < (h >> i); ++y) {
      const uint8_t v = 17 + i + y;
      for (unsigned x = 0; x < w; ++x) {
        const auto *p = base + y*g.stride + x*(dst10 ? 2 : 1);
        if (dst10) assert(p[1] == v && p[0] == (src10 ? v : 0));
        else assert(p[0] == v);
      }
    }
    assert(std::all_of(base + (h >> i)*g.stride, raw.data() + (i ? g.rawBytes : g.uvOffset),
                       [](uint8_t x) { return x == 0; }));
  }
  auto good = view;
  view.plane[0].height = h + 128; view.plane[1].height = h/2 + 64; assert(!valid());
  view = good; view.plane[0].height = h-2; assert(!valid());
  view = good; --view.plane[0].height; assert(!valid());
  view = good; --view.plane[1].width; assert(!valid());
  view = good; view.plane[1].offset = 512 + pitch * 100; assert(!valid());
  if (src10) { view = good; ++view.plane[0].offset; assert(!valid()); }
  return true;
}
} // namespace

int main()
{
  iris.args = HevcEnabled;
  iris.slots.limit = 2;
  iris.wideHevc = iris.wideAvc = true;
  piano_video_enc_10bit = 1;
  root = new SurfaceRoot;
  IOService::matchingService = root;
  IOMemoryDescriptor::readSource = [](uint64_t address, uint64_t bytes, task_t owner) {
    const auto &buffer = currentSource(sourceFormat);
    assert(sourceLocked && address == uintptr_t(buffer.data()) && bytes == buffer.size() && owner == &task);
    ++maps;
    return true;
  };
  unsigned surfaces = 0;
  for (bool src : {false,true}) for (bool dst : {false,true}) surfaces += padded(3840,2160,src,dst);
  unsigned pools = negotiate(cc("avc1"),640,480,false,30,9);
  pools += negotiate(cc("avc1"),4096,2160,false,120,17);
  pools += negotiate(cc("hvc1"),4096,2160,false,30,7);
  pools += negotiate(cc("hvc1"),4096,2160,true,60,8);
  unsigned pairs = concurrent(false) + concurrent(true);
  IOService::matchingService = nullptr;
  root->release();
  assert(unlocks == locks && releases == leases && !sourceLocked);
  std::printf("VT padded %u/4, pools %u/4, same-client pairs %u/2\n", surfaces, pools, pairs);
  return surfaces != 4 || pools != 4 || pairs != 2;
}
