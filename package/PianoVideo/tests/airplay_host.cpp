// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// A screen sender's session against the real VT dispatcher, worker, converters and serializer: the formats it may hand
// over, buffers that go stale, padded rows, a receiver that changes size or comes back, and what the log says of it.
// The transport harness, the surface client and the native model are vt_encode_host's.
//   airplay_host          every case
//   airplay_host <case>   one case by name, so a tree that fails one still reports the others
#include <algorithm>
#include <mutex>
#include <string>
#include <vector>
#define PIANO_VIDEO_VT_ENCODER_HOST_TEST
#include "vt_cancel_kernel_shim.h"

namespace airplay {
std::mutex logLock;
std::vector<std::string> logLines;
// The worker's lines too: the shim captures one thread only.
__attribute__((format(printf, 1, 2))) void log(const char *fmt, ...)
{
  char line[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  std::lock_guard guard(logLock);
  logLines.emplace_back(line);
}
} // namespace airplay
#define IOLog airplay::log
#define main vt_encode_host_main   // never called; it leaves out main's implicit return
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#include "vt_encode_host.cpp"
#pragma clang diagnostic pop
#undef main

namespace {
unsigned logged(const std::string &text)
{
  std::lock_guard guard(airplay::logLock);
  return unsigned(std::count_if(airplay::logLines.begin(), airplay::logLines.end(),
                                [&](const std::string &line) { return line.find(text) != std::string::npos; }));
}

constexpr Time at(int64_t value, int32_t scale = 90000) { return {value, scale, 1, 0}; }
void set(Harness &h, const char *name, const std::function<int(Plist &)> &make, int status = 0)
{
  assert(!h.send(setValue(h, name, make)));
  h.expect(cc("eset"), status);
}

// One IOSurface behind the client's next frames.
struct Shown {
  const EncoderSurfaceFixture &pixels;
  EncoderSurfaceFixture::Record record;
  explicit Shown(const EncoderSurfaceFixture &p) : pixels(p), record(p.record(SurfaceID)) {
    paddedSource = &pixels;
    paddedRecord = &record;
  }
  ~Shown() { paddedSource = nullptr; paddedRecord = nullptr; }
};

// A Main10 session publishes the P010 pool when its profile arrives.
void createHevc(Harness &h, bool tenBit, uint32_t width = geometry.width, uint32_t height = geometry.height)
{
  assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HevcHostID)));
  h.expect(cc("+enc"), 0);
  if (tenBit) set(h, "ProfileLevel", [](Plist &p) { return p.string("HEVC_Main10_AutoLevel"); });
  h.configure(width, height, tenBit);
}
void finish(Harness &h, int status = 0)
{
  h.control(cc("einv"), status);
  h.waitWorker();
  h.destroySession();
}
const hevcfixture::Fixture &main10(bool fullRange)
{
  static const hevcfixture::Fixture video(10, false, 1920, 1088, 150, 8, 0);
  static const hevcfixture::Fixture full(10, false, 1920, 1088, 150, 8, 0, &hevcFullRangeVui);
  return fullRange ? full : video;
}

// Eight layouts against both depths. The 14 cases of the first matrix and the full range P010 pair: a format the
// session offers is encoded to the last byte, every other one is refused before the hardware sees it.
void formats()
{
  constexpr uint32_t layouts[] = {enc::k420v, enc::k420f, enc::kf420, enc::kBgra, enc::kX420, enc::kXF20, cc("v308"), cc("x444")};
  unsigned accepted = 0, refused = 0;
  iris.args = HevcEnabled;
  piano_video_enc_10bit = 1;
  for (const bool ten : {false, true})
    for (const uint32_t layout : layouts) {
      const bool offered = enc::isP010(layout) || layout == enc::k420v || layout == enc::k420f ||
                           (!ten && (layout == enc::kf420 || layout == enc::kBgra));
      const bool known = enc::isP010(layout) || layout == enc::k420v || layout == enc::k420f || layout == enc::kf420 || layout == enc::kBgra;
      const EncoderSurfaceFixture pixels(geometry.width, geometry.height, known ? layout : enc::k420v, 64);
      Shown shown(pixels);
      EncoderSurfaceFixture::put(shown.record, 0x48, layout, 4);
      iris.probeSets = ten ? &main10(enc::isFullRange(layout)) : nullptr;
      Harness h;
      h.anyFragments = true;
      createHevc(h, ten);
      const auto submits = iris.submits.load(), reserves = iris.reserves.load();
      assert(!h.send(h.frame(), SurfaceID));
      h.expect(cc("efrm"), offered ? 0 : vtencode::Parameter);
      if (offered) {
        const auto [id, sample] = h.emission(0);
        assert(!sample.empty() && !h.ack(id));
        assert(iris.submits == submits + 1 && iris.preparedSettings.tenBit == ten);
        // The stream carries the range of its first picture.
        assert(iris.preparedSettings.fullRange == (layout == enc::k420f || layout == enc::kf420 || layout == enc::kXF20));
        ++accepted;
      } else {
        assert(iris.submits == submits && iris.reserves == reserves);
        ++refused;
      }
      finish(h);
    }
  iris.probeSets = nullptr;
  piano_video_enc_10bit = 0;
  assert(accepted == 10 && refused == 6);
  printf("airplay formats PASS: %u encoded, %u refused\n", accepted, refused);
}

// A buffer the sender kept from before a change: from the packed pool after Main10, of the last picture size, and one
// whose layout moves between its lookup and its lock.
void staleExport()
{
  iris.args = HevcEnabled;
  piano_video_enc_10bit = 1;
  const EncoderSurfaceFixture packed(geometry.width, geometry.height, enc::kBgra, 128), ten(geometry.width, geometry.height, enc::kX420, 256),
    small(1280, 720, enc::kX420, 256);
  Harness h;
  h.anyFragments = true;
  createHevc(h, false);
  assert(!h.send(setValue(h, "ProfileLevel", [](Plist &p) { return p.string("HEVC_Main10_AutoLevel"); })));
  h.expectAttributes(geometry.width, geometry.height, true);
  h.expect(cc("eset"), 0);
  const auto submits = iris.submits.load(), mapped = maps.load();
  for (const auto *old : {&packed, &small}) {
    Shown shown(*old);
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), vtencode::Parameter);
  }
  assert(iris.submits == submits && maps == mapped && locks == unlocks && leases == releases);
  iris.probeSets = &main10(false);
  {
    Shown shown(ten);
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, sample] = h.emission(0);
    assert(!sample.empty() && !h.ack(id));
  }
  finish(h);
  iris.probeSets = nullptr;
  piano_video_enc_10bit = 0;

  Harness moved;
  moved.create();
  for (auto *change : {&changedLayout, &changedFormat}) {
    *change = true;
    assert(!moved.send(moved.frame(), SurfaceID));
    moved.expect(cc("efrm"), vtencode::Parameter);
    *change = false;
  }
  assert(iris.submits == submits + 1 && locks == unlocks && leases == releases);
  assert(!moved.send(moved.frame(), SurfaceID));   // the refusals did not harm the session
  moved.expect(cc("efrm"), 0);
  const auto [id, sample] = moved.emission(0, true);
  assert(!sample.empty() && !moved.ack(id));
  finish(moved);
  puts("airplay stale export PASS: 4 stale buffers refused, both sessions went on");
}

// Rows longer than the picture, planes in either order: no padding byte reaches the encoder, at either depth and size.
void paddedRow()
{
  iris.args = HevcEnabled;
  iris.wideHevc = true;
  piano_video_enc_10bit = 1;
  unsigned pictures = 0;
  for (const auto [width, height] : {std::pair{1920u, 1080u}, std::pair{3840u, 2160u}})
    for (const uint32_t layout : {enc::k420v, enc::k420f, enc::kf420, enc::kBgra, enc::kX420, enc::kXF20}) {
      const bool ten = enc::isP010(layout);
      // The model's Main10 parameter sets are 1080p, and one planar and one full range layout show the size.
      if (width != 1920 && layout != enc::k420v && layout != enc::kf420) continue;
      iris.probeSets = ten ? &main10(enc::isFullRange(layout)) : nullptr;
      Harness h;
      h.anyFragments = true;
      createHevc(h, ten, width, height);
      for (const unsigned padding : {64u, 256u, 4096u}) {
        const EncoderSurfaceFixture pixels(width, height, layout, padding, padding == 256 && layout != enc::kBgra);
        assert(pixels.planes[0].stride > pixels.rowBytes(0));
        Shown shown(pixels);
        assert(!h.send(h.frame(), SurfaceID));
        h.expect(cc("efrm"), 0);
        const auto [id, sample] = h.emission(0);
        assert(!sample.empty() && !h.ack(id));
        ++pictures;
      }
      finish(h);
    }
  iris.probeSets = nullptr;
  iris.wideHevc = false;
  piano_video_enc_10bit = 0;
  printf("airplay padded row PASS: %u pictures, no padding byte in any\n", pictures);
}

// The core is free once the last stream has left it; until then a prepare is Busy.
void prepareWhenFree(Harness &h, const Uuid &uuid)
{
  for (unsigned tries = 0;; ++tries) {
    assert(!h.send(h.request(cc("epfr"), uuid)));
    const auto reply = h.receive();
    Message m;
    assert(m.read(reply) && m.h.type == cc("epfr") && m.uuid == uuid);
    const int status = int32_t(be32(m.getFixed<4>(cc(",err"), cc("=s32"))));
    if (!status) return;
    assert(status == vtencode::Busy && tries < 3000);
    IOSleep(1);
  }
}

// The receiver changes the picture size or comes back: the sender drops its session and opens the next one, under the same
// UUID, while the hardware is still closing the last stream.
void renegotiation()
{
  iris.args = HevcEnabled;
  Harness h;
  h.anyFragments = true;
  h.create(false);
  const EncoderSurfaceFixture first(geometry.width, geometry.height, enc::k420v, 64), next(1280, 720, enc::k420f, 64);
  {
    Shown shown(first);
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, sample] = h.emission(0);
    assert(!sample.empty() && !h.ack(id));
  }
  {
    std::lock_guard guard(iris.lock);
    iris.holdClose = true;
  }
  h.destroySession();
  h.empty();
  assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HevcHostID)));
  h.expect(cc("+enc"), 0);
  h.configure(1280, 720);
  {
    std::lock_guard guard(iris.lock);
    iris.holdClose = false;
    iris.cv.notify_all();
  }
  prepareWhenFree(h, SessionID);
  assert(iris.preparedGeometry.width == 1280 && iris.encoderCodec == enc::CodecEncodeHevc);
  {
    Shown shown(next);
    assert(!h.send(h.frame(at(3000)), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, sample] = h.emission(0);
    assert(!sample.empty() && !h.ack(id));
  }
  assert(iris.preparedSettings.fullRange || !iris.preparedSettings.tenBit);
  finish(h);
  puts("airplay renegotiation PASS: AVC 1920x1080 to HEVC 1280x720 under one UUID while the old stream closed");
}

// The sender opens and configures its next session before it drops the last one, which goes on encoding meanwhile.
void overlap()
{
  constexpr Uuid NextID{9};
  iris.args = Enabled;
  Harness h;
  h.create();
  uint64_t last = 0;
  unsigned pictures = 0;
  Message m;
  const auto picture = [&](const Uuid &uuid) {
    ++pictures;
    assert(!h.send(h.frame(at(3000 * pictures), uuid, pictures), SurfaceID));
    h.expect(cc("efrm"), 0);
    e2host::FragmentReader reader;
    for (;;) {
      const auto b = h.receive();
      assert(m.read(b) && m.h.type == cc("Eemt") && m.uuid == uuid && reader.receive(b, uuid));
      if (m.h.flags == FlagHostRequest) break;
    }
    // Every emission of the transport has its own number, whichever session it is from.
    assert(reader.frame.token == int64_t(pictures) && !reader.sample.empty() && m.h.request > last);
    last = m.h.request;
    assert(!h.ack(last, uuid));
  };
  picture(SessionID);

  auto create = h.request(cc("+enc"), NextID);
  word(create, cc(",cod"), cc("=s32"), cc("avc1"));
  word(create, cc(",ver"), cc("=u32"), 6);
  Plist id;
  parameter(create, cc(",cid"), cc("=pls"), plistBytes(id, id.string(vtencode::HostID)));
  assert(!h.send(create));
  h.expect(cc("+enc"), 0);
  assert(!h.send(h.createRequest()));   // a live UUID is still refused
  h.expect(cc("+enc"), vtencode::InvalidSession);
  picture(SessionID);
  auto start = h.request(cc("esta"), NextID);
  Bytes size(8);
  put32(size.data(), geometry.width);
  put32(size.data() + 4, geometry.height);
  parameter(start, cc(",vdi"), cc("=wxh"), size);
  assert(!h.send(start));
  const auto attributes = h.receive();
  assert(m.read(attributes) && m.h.type == cc("Epba") && m.uuid == NextID);
  auto ack = messageBytes(cc("Epba"), FlagGuestReply, NextID, m.h.request);
  word(ack, cc(",err"), cc("=s32"), 0);
  assert(!h.send(ack));
  h.expect(cc("esta"), 0);
  picture(SessionID);

  h.destroySession();
  prepareWhenFree(h, NextID);
  picture(NextID);
  picture(NextID);
  h.close();   // the client goes with a session open
  assert(iris.legacySlot().phase == stream::Owner::Idle);
  printf("airplay overlap PASS: %u pictures over two sessions\n", pictures);
}

// A still screen: one pixel buffer several times in flight. Each frame has its own token and time.
void stillScreen()
{
  iris.args = Enabled;
  Harness h;
  h.anyFragments = true;
  h.create();
  iris.deferOutput = true;
  const auto submits = iris.submits.load();
  for (int i = 0; i < 3; ++i) {
    assert(!h.send(h.frame(at(1500 * i), SessionID, 100 + i), SurfaceID));
    h.expect(cc("efrm"), 0);
  }
  assert(!h.send(h.frame(at(4500), SessionID, 102), SurfaceID));   // a token names one frame
  h.expect(cc("efrm"), vtencode::Parameter);
  iris.deferOutput = false;
  for (int i = 0; i < 3; ++i) {
    const auto [id, sample] = h.emission(0, false, 100 + i);
    validateSample(sample, at(1500 * i), !i);
    assert(!h.ack(id));
  }
  assert(iris.submits == submits + 3);
  finish(h);
  puts("airplay still screen PASS: one buffer three times in flight");
}

// Uneven capture times come back as they went in, a drain ends at its cutoff and the stream goes on without a new prepare.
void timestampsAndDrain()
{
  iris.args = Enabled;
  Harness h;
  h.anyFragments = true;
  h.create();
  h.control(cc("epfr"), 0);
  const auto prepares = iris.prepares.load(), drains = iris.drains.load(), resumes = iris.resumes.load();
  // 60, 24 and 120 Hz gaps, a 2 s pause, then a clock with another scale.
  const Time times[] = {at(0), at(1500), at(5253), at(6003), at(186003), at(2100000000, 1000000000)};
  unsigned count = 0;
  for (unsigned round = 0; round < 2; ++round) {
    iris.deferOutput = true;
    const unsigned begin = round * 3;
    for (unsigned i = begin; i < begin + 3; ++i) {
      assert(!h.send(h.frame(times[i], SessionID, i + 1, 0, Uuid{uint8_t(20 + i)}), SurfaceID));
      h.expect(cc("efrm"), 0);
    }
    h.flush(times[begin + 2]);
    for (unsigned i = begin; i < begin + 3; ++i) {
      const auto [id, sample] = h.emission(0, false, i + 1, Uuid{uint8_t(20 + i)});
      validateSample(sample, times[i], !i);
      assert(!h.ack(id));
      ++count;
    }
    h.expect(cc("ecfr"), 0);
    h.empty();
    assert(iris.drains == drains + round + 1 && iris.resumes == resumes + round + 1 && iris.prepares == prepares);
    iris.deferOutput = false;
  }
  finish(h);
  printf("airplay timestamps and drain PASS: %u pictures, two drains, one prepare\n", count);
}

// What a stock encoder takes as a wish is taken here, before and during the stream; the native session keeps to what the
// core can program. A change that needs another stream is still refused once the stream runs.
void hints()
{
  iris.args = HevcEnabled;
  const auto wishes = [](Harness &h) {
    set(h, "ExpectedFrameRate", [](Plist &p) { return p.integer(120); });
    set(h, "RealTime", [](Plist &p) { return p.boolean(true); });
    set(h, "AllowFrameReordering", [](Plist &p) { return p.boolean(false); });
    set(h, "PrioritizeEncodingSpeedOverQuality", [](Plist &p) { return p.boolean(true); });
  };
  Harness h;
  h.anyFragments = true;
  createHevc(h, false);
  wishes(h);
  set(h, "AverageBitRate", [](Plist &p) { return p.integer(60000000); });
  set(h, "MaxKeyFrameIntervalDuration", [](Plist &p) { return p.integer(100000); });
  h.control(cc("epfr"), 0);
  assert(iris.preparedSettings.fps == enc::kMaxFps && iris.preparedSettings.bitrate == 60000000 && enc::admitted(iris.preparedSettings));
  wishes(h);
  assert(e2host::PlistView(*copyValue(h, "ExpectedFrameRate")).integer(0) == 120);
  set(h, "ProfileLevel", [](Plist &p) { return p.string("HEVC_Main_AutoLevel"); });   // the profile it already has
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  const auto [id, sample] = h.emission(0);
  assert(!sample.empty() && !h.ack(id));
  finish(h);

  // Past the core's range the nearest rate it has is programmed; a data rate limit bounds the target.
  for (const bool limited : {false, true}) {
    Harness wide;
    createHevc(wide, false);
    set(wide, "AverageBitRate", [](Plist &p) { return p.integer(INT32_MAX); });
    if (limited)
      set(wide, "DataRateLimits", [](Plist &p) {
        const int pair[] = {p.integer(1500000), p.integer(1)};
        return p.array(pair, 2);
      });
    wide.control(cc("epfr"), 0);
    assert(iris.preparedSettings.bitrate == (limited ? 12000000u : enc::kHevcMaxBitrateHardware));
    finish(wide);
  }
  puts("airplay hints PASS: taken before and during the stream, inside the core's range");
}

// The sender follows the network: a new rate and key frame distance reach the running stream before its next picture.
void liveRate()
{
  iris.args = HevcEnabled;
  Harness h;
  h.anyFragments = true;
  createHevc(h, false);
  set(h, "AverageBitRate", [](Plist &p) { return p.integer(8000000); });
  const auto prepares = iris.prepares.load();
  for (const int rate : {8000000, 3000000, 12000000}) {
    set(h, "AverageBitRate", [&](Plist &p) { return p.integer(rate); });
    set(h, "MaxKeyFrameInterval", [&](Plist &p) { return p.integer(rate / 100000); });
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, sample] = h.emission(0);
    assert(!sample.empty() && !h.ack(id));
    assert(iris.preparedSettings.bitrate == uint32_t(rate) && iris.preparedSettings.gop == uint32_t(rate / 100000));
  }
  assert(iris.prepares == prepares + 1);
  set(h, "Quality", [](Plist &p) { return p.real(doubleBits(0.5)); }, vtencode::ReadOnly);   // another rate control
  finish(h);
  puts("airplay live rate PASS: three rates in one stream");
}

// The sender names its colour space. The names are kept and travel in the sample's format description.
void colour()
{
  iris.args = HevcEnabled;
  const auto contains = [](const Bytes &b, const char *text) {
    return std::search(b.begin(), b.end(), text, text + strlen(text)) != b.end();
  };
  constexpr const char *keys[] = {"CVImageBufferColorPrimaries", "CVImageBufferTransferFunction", "CVImageBufferYCbCrMatrix"};
  for (const bool wide : {false, true}) {
    Harness h;
    h.anyFragments = true;
    createHevc(h, false);
    set(h, "ColorPrimaries", [&](Plist &p) { return p.string(wide ? "P3_D65" : "ITU_R_709_2"); });
    set(h, "TransferFunction", [](Plist &p) { return p.string("ITU_R_709_2"); });
    set(h, "YCbCrMatrix", [](Plist &p) { return p.string("ITU_R_709_2"); });
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, sample] = h.emission(0);
    assert(!h.ack(id));
    validateHevcSample(sample, true);   // the configuration record is untouched
    for (const char *key : keys) assert(contains(sample, key) == wide);   // unnamed reads as BT.709
    assert(contains(sample, "P3_D65") == wide);
    assert(!iris.preparedSettings.transfer);
    finish(h);
  }
  puts("airplay colour PASS: P3 named in the sample, BT.709 left unnamed");
}

// The log says what the stream was: format, chroma, first picture, longest gap, spans, and each setting refused.
void observation()
{
  iris.args = HevcEnabled;
  {
    std::lock_guard guard(airplay::logLock);
    airplay::logLines.clear();
  }
  Harness h;
  h.anyFragments = true;
  createHevc(h, false);
  for (int i = 0; i < 2; ++i)
    set(h, "ProfileLevel", [](Plist &p) { return p.string("HEVC_Main444_AutoLevel"); }, vtencode::Parameter);
  assert(logged("refused setting ProfileLevel = HEVC_Main444_AutoLevel status -12902") == 1);
  const EncoderSurfaceFixture video(geometry.width, geometry.height, enc::k420f, 64), packed(geometry.width, geometry.height, enc::kBgra, 64);
  for (int i = 0; i < 4; ++i) {
    Shown shown(i < 2 ? video : packed);
    assert(!h.send(h.frame(at(1500 * i), SessionID, i + 1), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, sample] = h.emission(0, false, i + 1);
    assert(!sample.empty() && !h.ack(id));
    assert(logged("first picture after") == 1);
  }
  assert(logged("HEVC 4:2:0 8-bit full range 1920x1080 from 420f, fps 30 bitrate 2000000") == 1);
  assert(!logged(" end: "));
  finish(h);
  assert(logged("end: accepted 4 delivered 4 failed 0") == 1 && logged("pts span 50 ms") == 1 && logged("input changes 1") == 1);
  // A session without a frame has nothing to report.
  Harness idle;
  idle.create();
  finish(idle);
  assert(logged(" end: ") == 1);
  puts("airplay observation PASS: one line at the first picture, one at the end, each refused setting once");
}

constexpr struct { const char *name; void (*run)(); } Cases[] = {
  {"formats", formats}, {"stale-export", staleExport}, {"padded-row", paddedRow}, {"renegotiation", renegotiation},
  {"overlap", overlap}, {"still-screen", stillScreen}, {"timestamps-drain", timestampsAndDrain}, {"hints", hints}, {"live-rate", liveRate},
  {"colour", colour}, {"observation", observation}
};
} // namespace

int main(int argc, char **argv)
{
  iris.slots.limit = 1;
  root = new SurfaceRoot;
  IOService::matchingService = root;
  IOMemoryDescriptor::readSource = [](uint64_t address, uint64_t bytes, task_t owner) {
    const auto &buffer = currentSource(sourceFormat);
    assert(sourceLocked && address == uintptr_t(buffer.data()) && bytes == buffer.size() && owner == &task);
    ++maps;
    return true;
  };
  unsigned ran = 0;
  for (const auto &item : Cases) {
    if (argc > 1 && strcmp(argv[1], item.name)) continue;
    item.run();
    ++ran;
  }
  assert(ran && unlocks == locks && releases == leases && !sourceLocked);
  IOService::matchingService = nullptr;
  root->release();
  printf("airplay_host: %u cases PASS\n", ran);
}
