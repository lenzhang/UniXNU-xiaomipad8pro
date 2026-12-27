// SPDX-License-Identifier: GPL-2.0-or-later
// The external display's sound with the driver's own code on both sides: the sink's EDID, the link's registers (a model that has no
// words without its clocks), DpSoundPort and AudioDisplay against a DSP model that owns the period memory. The model fails the test
// when a link clock stops, or the period memory is reused, while the DSP may still read or send.
#include "AudioDisplay.h"
#include "AudioDisplayHost.h"
#include "DpSession.h"
#include "DpSound.h"
#include "gpl-2.0-only/DpSoundLink.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace pianodp;
using pianoaudio::DisplayShown;
static const char *group;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s, line %d: %s\n", group, __LINE__, #c); std::exit(1); } } while (0)

static uint32_t le32(const uint8_t *p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

// ------------------------------------------------------------------------------------------------------------------ the EDID
using Edid = std::array<uint8_t, 256>;
struct Sad { uint8_t format, rates, widths; };

static Edid makeEdid(std::vector<Sad> sads, bool basic = false)
{
  Edid e{};
  for (unsigned i = 1; i <= 6; ++i) e[i] = 255;
  e[18] = 1; e[19] = 4; e[20] = 128; e[126] = 1;
  uint8_t *cta = e.data() + 128;
  cta[0] = 2; cta[1] = 3; cta[3] = basic ? 0x40 : 0;
  unsigned at = 4;
  cta[at++] = 0x41; cta[at++] = 16;
  if (!sads.empty()) cta[at++] = uint8_t(0x20 | sads.size() * 3);
  for (const Sad &s : sads) { cta[at++] = s.format; cta[at++] = s.rates; cta[at++] = s.widths; }
  cta[2] = uint8_t(at);
  for (unsigned start : {0u, 128u})
    for (unsigned i = 0; i < 127; ++i) e[start + 127] -= e[start + i];
  return e;
}
static bool usable(const Edid &e)
{
  EdidInfo info;
  return parseEdid(e.data(), e.size(), info) == EdidStatus::Ok && dpSoundUsable(e.data(), 1u + info.extensionCount);
}
static constexpr uint8_t kLpcm2 = 9, kLpcm8 = 15, kLpcm1 = 8, kAc3 = 0x15;

static void capability()
{
  CHECK(usable(makeEdid({{kLpcm2, 0x04, 0x07}})) && usable(makeEdid({{kAc3, 7, 80}, {kLpcm8, 0x7f, 0x07}})));
  CHECK(usable(makeEdid({{kLpcm2, 0x07, 0x01}})));   // 16 bits alone: the low ones are dropped by the sink
  CHECK(usable(makeEdid({}, true)) && usable(makeEdid({{kAc3, 7, 80}}, true)));
  CHECK(!usable(makeEdid({})));
  // The gate there was before, EdidInfo::hasAudio(), took all three.
  for (const Sad &s : {Sad{kAc3, 7, 80}, Sad{kLpcm1, 7, 7}, Sad{kLpcm2, 0x03, 7}}) {
    const Edid e = makeEdid({s});
    EdidInfo info;
    CHECK(parseEdid(e.data(), e.size(), info) == EdidStatus::Ok && info.hasAudio() && !usable(e));
  }
  // An extension that was not verified is not read, nor one that runs over its end.
  Edid e = makeEdid({{kLpcm2, 4, 7}});
  CHECK(!dpSoundUsable(e.data(), 1) && !dpSoundUsable(nullptr, 2) && !dpSoundUsable(e.data(), 5));
  e[134] = 0x3f;
  CHECK(!dpSoundUsable(e.data(), 2));
}

// ------------------------------------------------------------------------------------------------------------- the link's words
struct LinkModel {
  std::map<uint32_t, uint32_t> words;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
  bool clocks = false, stuck = false;
  uint32_t rateKhz = 540000;
  unsigned lanes = 4;
  uint32_t read(uint32_t at) { return clocks ? words[at] : UINT32_MAX; }
  void write(uint32_t at, uint32_t v)
  {
    CHECK(clocks);
    writes.push_back({at, v});
    if (!stuck) words[at] = v;
  }
  bool soundOn() { return sm8750dp::dpSoundOn(*this, rateKhz, lanes); }
  bool soundOff() { return sm8750dp::dpSoundOff(*this); }
  bool sounding() { return words[sm8750dp::kSoundConfig] & 1; }
};

static void registers()
{
  LinkModel m;
  CHECK(!m.soundOn() && !m.soundOff() && m.writes.empty());   // no clock: no access
  m.clocks = true;
  m.rateKhz = 810000;
  m.lanes = 2;
  m.words[0x22c] = 7;
  m.words[0x44] = 0x1ff3;
  CHECK(m.soundOn());
  // Linux's writes for two channels on two HBR3 lanes over these words (msm_dp_audio_prepare; the donor's dp_d6_handoff_host.cpp).
  const std::vector<std::pair<uint32_t, uint32_t>> linux{
    {0x228, 0x100066}, {0x22c, 4}, {0x240, 0xce020000}, {0x244, 0x67010000}, {0x230, 0x67010000}, {0x234, 0x33443517}, {0x2a8, 0x84840000},
    {0x2ac, 0x3344d71b}, {0x278, 0xd8050000}, {0x27c, 0x4b0f}, {0x290, 0x71060000}, {0x294, 0x4b0f}, {0x210, 0x80004130}, {0x44, 0xfe8}, {0x200, 1}};
  CHECK(m.writes == linux && m.soundOff() && m.writes.back() == (std::pair<uint32_t, uint32_t>{0x200, 0}));
  const std::pair<uint32_t, uint32_t> rates[] = {{162000, 0x80004100}, {270000, 0x80004110}, {540000, 0x80004120}};
  for (const auto &[rate, acr] : rates)
    for (const auto &[lanes, level] : {std::pair{1u, 14u}, {2u, 8u}, {4u, 5u}}) {
      m.rateKhz = rate;
      m.lanes = lanes;
      CHECK(m.soundOn() && m.words[0x210] == acr && (m.words[0x44] & 0x1f) == level && m.soundOff());
    }
  m.stuck = true;
  CHECK(!m.soundOn());
}

// ------------------------------------------------------------------------------------------------------------------ the packets
struct Block { uint32_t iid, id; std::vector<uint8_t> body; };
static std::vector<Block> blocks(const uint8_t *p, uint32_t n)
{
  std::vector<Block> out;
  uint32_t at = 40;
  while (at < n) {
    const uint32_t size = le32(p + at + 8);
    CHECK(at + 16 + size <= n);
    out.push_back({le32(p + at), le32(p + at + 4), {p + at + 16, p + at + 16 + size}});
    at += 16 + size;
  }
  CHECK(at == n && le32(p + 36) == n - 40 && le32(p) >> 8 == n);
  return out;
}

static void packets()
{
  uint8_t a[GPR_MAX_PACKET], b[GPR_MAX_PACKET];
  // The two graphs are the Speaker's, which Piano's DSP accepts, under other ids and with the other sink.
  const std::map<uint32_t, uint32_t> ids{
    {0x4005, 0x4011}, {0x6050, 0x6120}, {0x6051, 0x6122}, {0x6052, 0x6121}, {AR_MOD_TDM_SINK, 0x07001069},
    {0x4001, 0x4002}, {0x6001, 0x6030}, {0x6002, 0x6031}, {0x6003, 0x6032}, {0x6004, 0x6035}};
  const auto same = [&](uint32_t n, uint32_t m) {
    CHECK(n && n == m);
    for (uint32_t i = 0; i < n; i += 4) {
      const uint32_t w = le32(a + i);
      const auto to = ids.find(w);
      CHECK(le32(b + i) == (to == ids.end() ? w : to->second));
    }
  };
  same(ar_open_speaker_device(a, sizeof a, 1, 7), ar_display_open_device(b, sizeof b, 1, 7));
  same(ar_open_playback_stream(a, sizeof a, 1, 8), ar_display_open_stream(b, sizeof b, 1, 8));
  // The 24-bit formats differ from the 32-bit ones, which the shared builders make, in the sample's size and its top bit alone.
  const ArFormat f{48000, 32, 2};
  const auto formats = [&](uint32_t n, uint32_t m, std::vector<std::pair<uint32_t, uint32_t>> words) {
    CHECK(n && n == m);
    for (uint32_t i = 0; i < n; i += 4) {
      uint32_t w = le32(a + i);
      const auto to = ids.find(w);
      if (to != ids.end()) w = to->second;
      for (const auto &[from, now] : words) if (w == from && le32(b + i) != w) w = now;
      CHECK(le32(b + i) == w);
    }
  };
  const std::vector<std::pair<uint32_t, uint32_t>> pcm{{1u << 16 | 32, 1u << 16 | 24}, {31u << 16 | 32, 23u << 16 | 32}};
  formats(ar_config_playback_stream(a, sizeof a, 1, 9, &f), ar_display_config_stream(b, sizeof b, 1, 9), pcm);
  CHECK(blocks(b, ar_display_config_stream(b, sizeof b, 1, 9)).size() == 2);
  formats(ar_config_playback_shmem(a, sizeof a, 1, 9, &f), ar_display_config_shmem(b, sizeof b, 1, 9), pcm);
  formats(ar_config_speaker_mfc(a, sizeof a, 1, 9, &f), ar_display_config_mfc(b, sizeof b, 1, 9), {{2u << 16 | 32, 2u << 16 | 24}});
  const uint8_t sink[] = {
    0x60,0x80,0,0, 2,3,0,0, 1,0,0,0, 1,0,0,0, 22,0,0,0, 6,0x10,0,1, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0x58,0,0,0,
    0x21,0x61,0,0, 0x17,0x10,0,8, 16,0,0,0, 0,0,0,0, 0x80,0xbb,0,0, 24,0,2,0, 1,0,0,0, 0,0,0,0,
    0x21,0x61,0,0, 0x18,0x10,0,8, 8,0,0,0, 0,0,0,0, 1,0,0,0, 0,0,0,0,
    0x21,0x61,0,0, 0x54,0x11,0,8, 16,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0};
  CHECK(ar_display_config_sink(b, sizeof b, 1, 22) == sizeof sink && !std::memcmp(b, sink, sizeof sink));
  CHECK(!ar_display_config_sink(b, 100, 1, 1) && !ar_display_open_stream(b, 200, 1, 1));
}

// ------------------------------------------------------------------------------------------------------------------- the whole
struct Rig {
  struct Env {
    Rig *rig;
    int depth = 0;
    void lock() { CHECK(!depth++); }
    void unlock() { CHECK(!--depth); }
    void sleep(unsigned ms) { CHECK(!depth); for (unsigned i = 0; i < ms; ++i) rig->audio(); }
  } env{this};
  DpSoundPort<Env, LinkModel> port{env};
  LinkModel link;
  DpTrainingHpd hpd;
  StreamSession video;
  AudioDisplay d{};
  AudioDisplayFifo fifo{};
  alignas(4096) uint8_t dma[AUDIO_DP_DMA_BYTES]{};

  // The DSP.
  struct Held { uint8_t packet[GPR_MAX_PACKET]; };
  std::deque<std::pair<uint32_t, std::vector<uint8_t>>> answers;   // when, what
  std::deque<std::vector<uint8_t>> writes;
  std::vector<std::vector<uint8_t>> lost;     // answers held back: they come when the test lets them
  std::vector<int32_t> heard;                 // what left on the wire, 24 bits
  std::vector<uint8_t> lastDone;
  bool deviceOpen = false, streamOpen = false, deviceRuns = false, streamRuns = false, mapped = false;
  unsigned commandsOut = 0, periodsBack = 0, commandDelay = 1;
  uint32_t refuse = 0, silence = 0, badPeriod = 0, handle = 0x70;
  bool returnPeriods = true, dspUp = true, quiet = false, foreign = false;

  uint32_t now = 1000;
  bool want = false;
  unsigned changed = 0;
  std::string log;
  // The kext's own thread, when hal is set: the device macOS sees. Without it macOS plays on the Speaker.
  bool hal = false;
  DisplayShown shown;
  uint64_t failed = 0;
  unsigned published = 0, withdrawn = 0;

  Rig()
  {
    AudioDisplayOps o{};
    o.ctx = this;
    o.send = [](void *c, const uint8_t *p, uint32_t n) { return self(c).take(p, n); };
    o.offer = [](void *c) { return self(c).port.offer().generation; };
    o.claim = [](void *c, uint64_t g) { return int(self(c).port.claim(g)); };
    o.link = [](void *c, uint64_t g, int on) {
      const DpSoundRun r = self(c).port.run(g, on);
      return r == DpSoundPending ? int(ArLocalPending) : r == DpSoundDone ? 0 : -1;
    };
    o.release = [](void *c, uint64_t g) { CHECK(!self(c).deviceOpen && !self(c).streamOpen); self(c).port.release(g); };
    o.pull = [](void *c, int32_t *s, uint32_t n) { return audio_display_fifo_read(&self(c).fifo, s, n); };
    o.log = [](void *c, const char *s) { (self(c).log += s) += '\n'; };
    o.dma = dma;
    o.dma_phys = 0x9bb80000;
    audio_display_init(&d, &o);
    DpSoundClient client;
    client.context = this;
    client.changed = [](void *c) { CHECK(!self(c).env.depth); ++self(c).changed; };
    port.attach(client);
  }
  static Rig &self(void *c) { return *static_cast<Rig *>(c); }

  void answer(const GprPacket &q, uint32_t opcode, std::vector<uint32_t> payload, bool hold = false)
  {
    GprPacket r{};
    r.src_domain = q.dst_domain; r.dst_domain = q.src_domain; r.src_port = q.dst_port; r.dst_port = q.src_port;
    r.token = q.token; r.opcode = opcode;
    std::vector<uint8_t> out(GPR_MAX_PACKET);
    out.resize(gpr_encode(out.data(), GPR_MAX_PACKET, &r, payload.data(), uint32_t(payload.size() * 4)));
    CHECK(!out.empty());
    if (hold) lost.push_back(out);
    else answers.push_back({now + (opcode == AR_OP_WRITE_DONE ? 0 : commandDelay), out});
  }
  int take(const uint8_t *p, uint32_t n)
  {
    if (quiet || !dspUp) return -1;
    GprPacket q;
    CHECK(gpr_decode(p, n, &q) == GprOk);
    if (q.opcode == AR_OP_WRITE) {
      CHECK(q.dst_port == AR_IID_DP_SHMEM && q.src_port == AR_PORT_DP_DATA && streamRuns && deviceRuns && mapped && writes.size() < AUDIO_DP_DEPTH);
      writes.push_back({p, p + n});
      return 0;
    }
    CHECK(!foreign && ++commandsOut == 1);
    const uint32_t sg = q.payload_bytes >= 40 ? le32(q.payload + 36) : 0;
    const bool hold = q.opcode == silence, no = q.opcode == refuse;
    if (hold) silence = 0;
    if (no) refuse = 0;
    if (!no) switch (q.opcode) {
      case AR_OP_GRAPH_OPEN: {
        const bool dev = le32(p + 40 + 16 + 4) == AR_SG_DP_DEVICE;
        bool &open = dev ? deviceOpen : streamOpen;
        CHECK(!open);
        open = true;
        break;
      }
      case AR_OP_MEM_MAP: CHECK(!mapped); mapped = true; break;
      case AR_OP_MEM_UNMAP:
        CHECK(!streamRuns && le32(q.payload) == handle);
        if (!mapped) { answer(q, GPR_OP_BASIC_RESULT, {q.opcode, 1}, hold); return 0; }
        mapped = false;
        break;
      case AR_OP_GRAPH_START:
        CHECK(link.clocks && link.sounding());
        (sg == AR_SG_DP_DEVICE ? deviceRuns : streamRuns) = true;
        break;
      case AR_OP_GRAPH_STOP:
        if (sg == AR_SG_DP_STREAM) while (!writes.empty()) done();   // a stopped stream gives back what it has
        (sg == AR_SG_DP_DEVICE ? deviceRuns : streamRuns) = false;
        break;
      case AR_OP_GRAPH_CLOSE:
        if (sg == AR_SG_DP_DEVICE) {
          if (!deviceOpen) { answer(q, GPR_OP_BASIC_RESULT, {q.opcode, 0x13}, hold); return 0; }
          deviceOpen = deviceRuns = false;
        } else {
          if (!streamOpen) { answer(q, GPR_OP_BASIC_RESULT, {q.opcode, 0x13}, hold); return 0; }
          streamOpen = streamRuns = false;
        }
        break;
      default: break;
    }
    if (q.opcode == AR_OP_MEM_MAP && !no) answer(q, AR_OP_MEM_MAP_DONE, {++handle}, hold);
    else answer(q, GPR_OP_BASIC_RESULT, {q.opcode, no ? 1u : 0u}, hold);
    if (hold) commandsOut = 0;
    return 0;
  }
  void done()
  {
    const std::vector<uint8_t> w = writes.front();
    writes.pop_front();
    const uint8_t *q = w.data() + GPR_HEADER_BYTES;
    const uint32_t at = le32(q) - 0x9bb80000u;
    CHECK(le32(q + 4) == 1 && le32(q + 8) == handle && le32(q + 12) == AUDIO_DP_PERIOD_BYTES && at + AUDIO_DP_PERIOD_BYTES <= sizeof dma);
    for (uint32_t i = 0; i < AUDIO_DP_PERIOD_BYTES; i += 4) heard.push_back(int32_t(le32(dma + at + i)));
    GprPacket p;
    CHECK(gpr_decode(w.data(), uint32_t(w.size()), &p) == GprOk);
    answer(p, AR_OP_WRITE_DONE, {le32(q), le32(q + 4), le32(q + 8), std::exchange(badPeriod, 0u)});
    lastDone = answers.back().second;
    ++periodsBack;
  }

  // One millisecond: the DSP, the HAL device's engine, the audio driver's owner thread.
  int32_t sample = 0;
  void audio()
  {
    ++now;
    CHECK(link.clocks || !deviceRuns);        // the hazard itself
    if (now % 10 == 0 && returnPeriods && dspUp && deviceRuns && streamRuns && !writes.empty()) {
      CHECK(link.sounding());
      done();
    }
    if (now % 10 == 5 && want) {
      int32_t period[2 * 480];
      for (unsigned i = 0; i < 480; ++i) {
        ++sample;
        period[2 * i] = sample << 8;
        period[2 * i + 1] = -(sample << 8);
      }
      audio_display_fifo_write(&fifo, period, 480);
    }
    for (std::pair<uint32_t, std::vector<uint8_t>> a; !answers.empty() && answers.front().first <= now;) {
      a = answers.front();
      answers.pop_front();
      GprPacket p;
      CHECK(gpr_decode(a.second.data(), uint32_t(a.second.size()), &p) == GprOk);
      if (p.opcode != AR_OP_WRITE_DONE && commandsOut) --commandsOut;
      if (dspUp) CHECK(audio_display_receive(&d, a.second.data(), uint32_t(a.second.size())) == 1);
    }
    CHECK(audio_display_tick(&d, now, want, dspUp, dspUp && !quiet && !foreign) > 0);
    if (d.failed_generation) failed = d.failed_generation;
    for (DisplayShown::Step step; hal && (step = shown.next(port.offer(), failed)) != DisplayShown::Nothing;) {
      want = step == DisplayShown::Publish;   // macOS plays on the display's device as soon as it is there
      ++(want ? published : withdrawn);
      if (want) audio_display_fifo_restart(&fifo);
    }
    CHECK(audio_display_waiting(&d) == (d.active && d.seq.state == ArSeqWaiting && !d.unsent));
  }
  // The link's thread: a pass each 50 ms, as PianoDp::run() while a stream runs.
  void pass(unsigned times = 1)
  {
    while (times--) {
      if (video.generation() && link.clocks) port.service(link);
      env.sleep(50);
    }
  }
  void hpdLevel(bool high)
  {
    PortEvent e{};
    e.valid = e.dp = true;
    e.pin = 3;
    e.mux = kMuxDp4;
    e.hpd = high;
    routed = hpd.observe(e);
  }
  uint32_t routed = 0;
  void stream(bool sound = true)
  {
    CHECK(!video.generation());
    DpTrainingTicket t(hpd, routed);
    link.clocks = true;
    video.begin(t);
    pianodpd::Sink sink;
    sink.serial = 42;
    port.announce(video.generation(), sound, sink);
  }
  void plug(bool sound = true) { hpdLevel(true); stream(sound); }
  // PianoDp::drainStream(false) and the close after it. False: the route is kept and closed again later.
  // stays: the display does, and only its link goes (its sleep, a link that trains again).
  bool close(unsigned ms = 500, bool stays = false)
  {
    video.revoke();
    if (!port.drain(link, ms, stays)) return false;
    CHECK(audio_display_idle(&d) && !link.sounding() && !deviceOpen && !streamOpen);
    port.retire();
    video.drained();
    link.clocks = false;
    return true;
  }
  // PianoDp::drainStream(true): the DPU may be busy, then the picture stays.
  bool modeChange(bool busy)
  {
    if (!port.drain(link, 500, true) || busy) {
      port.resume();
      return false;
    }
    port.retire();
    video.revoke();
    video.drained();
    stream();
    return true;
  }
  void play()
  {
    want = true;
    audio_display_fifo_restart(&fifo);
    pass(12);
    CHECK(d.streaming && link.sounding() && deviceRuns && streamRuns && periodsBack);
  }
  bool silent() { return !d.active && !link.sounding() && !deviceRuns && !streamRuns; }
};

// Both channels, whole and in order, from the HAL's format to the DSP's.
static void channels()
{
  Rig r;
  r.plug();
  r.play();
  r.pass(40);
  size_t at = 0;
  while (at < r.heard.size() && !r.heard[at]) ++at;
  CHECK(at % 2 == 0 && r.heard.size() - at > 48000 && !r.fifo.dropped && !r.fifo.repeated && !r.fifo.refused);
  for (size_t i = at; i + 1 < r.heard.size(); i += 2) {
    CHECK(r.heard[i] == r.heard[at] + int32_t((i - at) / 2) && r.heard[i + 1] == -r.heard[i]);
    CHECK(r.heard[i] > -(1 << 23) && r.heard[i] < 1 << 23);
  }
  // The HAL device stops: the stream closes alone, the picture and its clocks stay, and it plays again.
  r.want = false;
  r.pass(4);
  CHECK(r.silent() && audio_display_idle(&r.d) && r.link.clocks && r.video.current(r.video.generation()) && !r.mapped);
  r.play();
  CHECK(r.close());
}

static void silentSink()
{
  Rig r;
  r.plug(false);
  r.want = true;
  r.pass(10);
  CHECK(r.silent() && !r.d.runs && r.link.writes.empty() && !r.port.offer().generation && r.close());
}

// The plug goes at every millisecond of a start, and with the DSP slow. The clocks stop only after the graph is closed.
static void lossDuringStart()
{
  for (unsigned delay : {1u, 7u})
    for (unsigned ms = 0; ms < 160; ms += delay == 1 ? 1 : 3) {
      Rig r;
      r.commandDelay = delay;
      r.plug();
      r.want = true;
      r.env.sleep(ms < 60 ? ms : 60);
      if (ms >= 60) {
        r.port.service(r.link);
        r.env.sleep(ms - 60);
      }
      r.hpdLevel(false);
      CHECK(!r.video.current(r.video.generation()) && r.close() && r.silent() && !r.mapped && !r.d.unconfirmed);
      r.pass(4);
      CHECK(audio_display_idle(&r.d) && !r.link.clocks);
    }
}

// The DSP keeps the periods or an answer: the claim holds the clocks until the graph is closed for certain.
static void stuck()
{
  for (uint32_t opcode : {AR_OP_GRAPH_CLOSE, AR_OP_GRAPH_STOP, AR_OP_MEM_UNMAP}) {
    Rig r;
    r.plug();
    r.play();
    r.silence = opcode;
    r.hpdLevel(false);
    unsigned tries = 0;
    while (!r.close()) {
      CHECK(r.link.clocks && ++tries < 60);
      r.env.sleep(100);
    }
    CHECK(tries >= 5 && !r.link.clocks);
  }
  Rig r;
  r.plug();
  r.play();
  r.returnPeriods = false;
  CHECK(!r.close(100) && r.link.clocks && r.d.pump.in_flight == AUDIO_DP_DEPTH);
  r.env.sleep(600);
  CHECK(r.close() && r.d.stale == AUDIO_DP_DEPTH);

  // The device graph's close is refused though it is open: that is no end, and the claim stays while it lasts.
  Rig s;
  s.plug();
  s.play();
  for (unsigned i = 0; i < 1500; ++i) {
    s.refuse = AR_OP_GRAPH_CLOSE;
    CHECK(!s.port.drain(s.link, 2) && s.link.clocks);
  }
  CHECK(s.d.unconfirmed == 1 && s.d.runs >= 3 && s.deviceOpen);
  s.refuse = 0;
  s.env.sleep(1200);
  CHECK(s.close());

  // Down with the DSP: nothing confirms, nothing is let go.
  Rig t;
  t.plug();
  t.play();
  t.dspUp = false;
  audio_display_dsp_down(&t.d, t.now);
  t.deviceRuns = true;
  for (unsigned i = 0; i < 10; ++i) CHECK(!t.close(500) && t.link.clocks);
  // Another life of it knows no graph: refusals say so.
  t.dspUp = true;
  t.deviceOpen = t.streamOpen = t.deviceRuns = t.streamRuns = t.mapped = false;
  t.writes.clear();
  t.answers.clear();
  t.commandsOut = 0;
  t.env.sleep(1200);
  CHECK(t.close());
}

// Answers of a generation that is gone.
static void stale()
{
  Rig r;
  r.plug();
  r.play();
  const auto old = r.lastDone;
  CHECK(r.close());
  r.hpdLevel(false);
  r.plug();
  r.play();
  const auto flight = r.d.pump.in_flight;
  CHECK(audio_display_receive(&r.d, old.data(), uint32_t(old.size())) == 1 && r.d.stale == 1 && r.d.pump.in_flight == flight && r.d.streaming);
  CHECK(r.close());

  // A map whose answer came too late is given back before the next stream uses the same memory.
  Rig s;
  s.plug();
  s.silence = AR_OP_MEM_MAP;
  s.want = true;
  s.pass(130);
  CHECK(s.lost.size() == 1 && s.mapped && audio_display_idle(&s.d));
  CHECK(audio_display_receive(&s.d, s.lost[0].data(), uint32_t(s.lost[0].size())) == 1);
  s.pass(30);
  CHECK(!s.mapped && !s.d.handle);
  s.want = false;
  s.pass();
  s.play();
  CHECK(s.close());

  // Others' packets are not taken.
  uint8_t p[GPR_MAX_PACKET];
  GprPacket q{};
  q.src_domain = GPR_DOMAIN_ADSP; q.dst_domain = GPR_DOMAIN_APPS; q.src_port = 1; q.dst_port = AR_PORT_APM; q.token = 0x8000; q.opcode = GPR_OP_BASIC_RESULT;
  const uint32_t w[] = {AR_OP_GRAPH_OPEN, 0};
  CHECK(!audio_display_receive(&s.d, p, gpr_encode(p, sizeof p, &q, w, 8)));
  q.token = AUDIO_DP_TOKENS + 5; q.dst_port = AR_PORT_DATA;
  CHECK(!audio_display_receive(&s.d, p, gpr_encode(p, sizeof p, &q, w, 8)));
}

static void churn()
{
  Rig r;
  uint64_t last = 0;
  for (unsigned i = 0; i < 40; ++i) {
    r.plug(i % 5 != 4);
    CHECK(r.video.generation() > last);
    last = r.video.generation();
    CHECK(!r.port.claim(last - 1) && !r.port.claim(last + 1));
    r.want = true;
    r.pass(i % 7);
    r.hpdLevel(false);
    CHECK(r.close() && r.silent());
    CHECK(r.port.run(last, true) == DpSoundRefused && !r.port.claim(last));
  }
  CHECK(!r.d.unconfirmed && !r.mapped);
}

static void modeSwitch()
{
  Rig r;
  r.plug();
  r.play();
  const auto before = r.video.generation();
  CHECK(!r.modeChange(true) && r.video.generation() == before && r.silent());
  r.pass(12);
  CHECK(r.d.streaming && r.d.generation == before);   // the picture stayed, so the sound comes back
  CHECK(r.modeChange(false) && r.video.generation() == before + 1);
  r.pass(12);
  CHECK(r.d.streaming && r.d.generation == before + 1 && r.close());
}

// The device macOS sees: there with the sound, through a mode change, gone with the plug or with a graph the DSP does not take.
static void speakerReturn()
{
  Rig r;
  r.hal = true;
  r.plug();
  r.pass(12);
  CHECK(r.d.streaming && r.shown.shown() && r.published == 1);
  CHECK(r.modeChange(false));
  r.pass(12);
  CHECK(r.d.streaming && r.published == 1 && !r.withdrawn);          // what played goes on
  CHECK(!r.modeChange(true));
  r.pass(12);
  CHECK(r.d.streaming && r.published == 1 && !r.withdrawn);
  CHECK(r.port.drain(r.link, 500, true));                            // a mode that never comes
  r.port.retire();
  r.pass(100);
  CHECK(!r.withdrawn);
  r.port.gone();                                                     // the display is taken away with it
  r.pass();
  CHECK(r.withdrawn == 1 && !r.want && r.close());
  for (unsigned plug = 2; plug < 6; ++plug) {
    r.plug();
    r.pass(plug == 3 ? 1 : 12);
    CHECK(r.published == plug && r.want);
    const uint32_t at = r.now;
    CHECK(r.close());
    CHECK(r.withdrawn == plug && !r.want && r.now - at < 100);       // back on the Speaker at once
  }
  r.refuse = AR_OP_GRAPH_START;
  r.plug();
  r.pass(100);
  CHECK(r.published == 6 && r.withdrawn == 6 && r.silent() && !r.want && r.close());
  r.plug();
  r.pass(12);
  CHECK(r.published == 7 && r.d.streaming && r.close());             // the next plug is tried anew
  r.plug(false);
  r.pass(12);
  CHECK(r.published == 7 && r.close());                              // a silent sink has no device
  // Another display in the same place is another device.
  DisplayShown s;
  DpSoundOffer o{1, false, {}};
  CHECK(s.next(o, 0) == DisplayShown::Publish && s.next(o, 0) == DisplayShown::Nothing);
  o.generation = 2;
  CHECK(s.next(o, 0) == DisplayShown::Nothing);
  o.sink.serial = 7;
  CHECK(s.next(o, 0) == DisplayShown::Withdraw && s.next(o, 0) == DisplayShown::Publish);
}

// The display sleeps while something plays: the link and its clocks go, the device stays and sounds again with the picture.
static void displaySleep()
{
  Rig r;
  r.hal = true;
  r.plug();
  r.pass(12);
  CHECK(r.d.streaming && r.published == 1);
  CHECK(r.close(500, true) && r.silent() && !r.link.clocks);
  r.pass(200);
  CHECK(r.published == 1 && !r.withdrawn && r.want && !r.d.streaming);
  const auto periods = r.periodsBack;
  r.stream();
  r.pass(12);
  CHECK(r.d.streaming && r.periodsBack > periods && r.published == 1 && !r.withdrawn);
  // Unplugged in its sleep: the Speaker again, at once.
  CHECK(r.close(500, true));
  r.port.gone();
  r.pass();
  CHECK(r.withdrawn == 1 && !r.want && r.silent());
}

static void sleepWake()
{
  Rig r;
  r.plug();
  r.play();
  r.hpdLevel(false);   // the port's pass while the system sleeps: the route is not live, the ticket is due
  CHECK(!r.video.current(r.video.generation()));
  CHECK(r.close() && !r.link.clocks && !r.video.generation());
  r.hpdLevel(true);    // the first pass after the wake trains the same display again
  r.stream();
  r.pass(12);
  CHECK(r.d.streaming && r.close());
}

// Refusals. The endpoint may be missing: then nothing is left behind, once, and the claim is free.
static void refused()
{
  for (uint32_t opcode : {AR_OP_GRAPH_OPEN, AR_OP_SET_CFG, AR_OP_MEM_MAP, AR_OP_GRAPH_PREPARE, AR_OP_GRAPH_START}) {
    Rig r;
    r.plug();
    r.refuse = opcode;
    r.want = true;
    r.pass(40);
    CHECK(r.silent() && !r.mapped && !r.deviceOpen && !r.streamOpen && audio_display_idle(&r.d) && r.d.runs == 1 && r.d.failed_generation);
    r.want = false;
    r.pass();
    r.play();                                         // the device was started again
    CHECK(r.close());
  }
  // The link refuses: a register that does not take the enable.
  Rig r;
  r.plug();
  r.link.stuck = true;
  r.want = true;
  r.pass(10);
  CHECK(!r.deviceRuns && audio_display_idle(&r.d) && r.d.failed_generation && r.close());
  // A running stream that breaks is built again.
  Rig s;
  s.plug();
  s.play();
  s.badPeriod = 5;
  s.pass(40);
  CHECK(s.d.streaming && s.d.runs == 2 && s.close());
}

// The charger's quiet and the other graphs' commands: nothing of ours goes out, and the start goes on after.
static void wire()
{
  Rig r;
  r.plug();
  r.foreign = true;
  r.want = true;
  r.pass(3);
  CHECK(!r.commandsOut && !r.deviceOpen);
  r.foreign = false;
  r.play();
  const auto sent = r.d.sent;
  r.quiet = true;
  r.pass(4);
  CHECK(r.d.sent <= sent + AUDIO_DP_DEPTH && r.d.streaming);
  CHECK(!r.close(200) && r.link.clocks);
  r.quiet = false;
  CHECK(r.close());
}

// The two clocks 200 ppm apart for a while: single frames, no gap.
static void drift()
{
  for (int ppm : {200, -200}) {
    AudioDisplayFifo f{};
    int32_t in[2 * 480]{}, out[2 * 480];
    double due = 0;
    uint32_t gaps = 0, last = 0;
    int32_t n = 1;
    for (unsigned ms = 1; ms <= 600000; ++ms) {
      due += 1 + ppm / 1e6;
      while (due >= 10) {
        due -= 10;
        for (unsigned i = 0; i < 480; ++i) in[2 * i] = in[2 * i + 1] = n++;
        CHECK(audio_display_fifo_write(&f, in, 480) == 480);
      }
      if (ms % 10 == 3) {
        const uint32_t got = audio_display_fifo_read(&f, out, 480);
        if (ms > 100) gaps += got != 480;
        for (uint32_t i = 0; i < got; ++i) {
          CHECK(!last || uint32_t(out[2 * i]) - last <= 2);
          last = uint32_t(out[2 * i]);
        }
      }
    }
    if (gaps || f.refused) std::fprintf(stderr, "%d ppm: %u gaps, %u dropped, %u repeated, level %d, average %d\n", ppm, gaps, unsigned(f.dropped), unsigned(f.repeated), int(f.level / 64), int(f.average / 64));
    CHECK(!gaps && !f.refused && (ppm > 0 ? f.dropped > 4000 && !f.repeated : f.repeated > 4000 && !f.dropped));
  }
}

int main()
{
  const std::pair<const char *, void (*)()> groups[] = {
    {"capability", capability}, {"registers", registers}, {"packets", packets}, {"channels", channels}, {"silent sink", silentSink},
    {"loss during start", lossDuringStart}, {"stuck", stuck}, {"stale", stale}, {"churn", churn}, {"mode switch", modeSwitch}, {"speaker return", speakerReturn},
    {"display sleep", displaySleep}, {"sleep and wake", sleepWake}, {"refused", refused}, {"wire", wire}, {"drift", drift}};
  unsigned count = 0;
  for (const auto &[name, run] : groups) {
    group = name;
    run();
    ++count;
  }
  std::printf("dp_sound_play_host: %u groups passed\n", count);
}
