// SPDX-License-Identifier: GPL-2.0-or-later
// Host model only. Real EDID, generation, PM, sequencing and period helpers.
// No DP module IDs or hardware. All sink, clock and DSP callbacks are fakes.
#include "AudioSequence.h"
#include "PianoGpr.h"
#include "DpSession.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace pianodp;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #c); std::exit(1); } } while (0)
using Edid = std::array<uint8_t, 256>;

static Edid sink(uint8_t format, uint8_t rates = 4, uint8_t widths = 5)
{
  Edid e{};
  for (unsigned i = 1; i <= 6; ++i) e[i] = 255;
  e[18] = 1;
  e[19] = 4;
  e[20] = 128;
  e[126] = 1;
  auto *cta = e.data() + 128;
  cta[0] = 2;
  cta[1] = 3;
  cta[2] = format ? 10 : 6;
  cta[4] = 0x41;
  cta[5] = 16; // 1080p60
  if (format) {
    cta[6] = 0x23;
    cta[7] = format;
    cta[8] = rates;
    cta[9] = widths;
  }
  for (unsigned start : {0u,128u})
    for (unsigned i = 0; i < 127; ++i) e[start + 127] -= e[start + i];
  return e;
}

static bool supports(const Edid &e)
{
  EdidInfo info;
  if (parseEdid(e.data(), e.size(), info) != EdidStatus::Ok || !info.hasVic(16)) return false;
  // The validated CTA collection may contain other blocks or SADs.
  // Require positive evidence for the exact format we would open.
  if (!info.hasAudio()) return false;
  const auto *cta = e.data() + 128;
  if (cta[0] != 2 || cta[2] > 127) return false;
  for (unsigned i = 4; i < cta[2];) {
    const unsigned tag = cta[i] >> 5;
    const unsigned length = cta[i++] & 31;
    if (length > cta[2] - i) return false;
    if (tag == 1)
      for (unsigned j = i; j + 2 < i + length; j += 3)
        if (((cta[j] >> 3) & 15) == 1 && (cta[j] & 7) &&
            (cta[j + 1] & 4) && (cta[j + 2] & 4)) return true;
    i += length;
  }
  return false;
}

static void capability()
{
  CHECK(supports(sink(9)));
  CHECK(!supports(sink(0)));
  CHECK(!supports(sink(17)));      // compressed-only
  CHECK(!supports(sink(8)));       // mono
  CHECK(!supports(sink(9, 2)));    // 44.1 kHz only
  CHECK(!supports(sink(9, 4, 1))); // no 24-bit support for this model's graph
  auto bad = sink(9);
  bad[135] ^= 1;
  CHECK(!supports(bad));
}

// Only the pump's ownership arithmetic is used. The wire builder targets
// Piano's existing playback stream and its bytes never leave this fixture.
static ArAnswer submit(ArPump &p)
{
  uint8_t packet[GPR_MAX_PACKET];
  const auto slot = ar_pump_free_slot(&p);
  CHECK(slot >= 0);
  const auto n = ar_pump_write(&p, packet, sizeof packet, 10);
  GprPacket header{};
  CHECK(n && gpr_decode(packet, n, &header) == GprOk && header.src_port == p.port);
  ArAnswer a{};
  a.opcode = p.capture ? AR_OP_READ_DONE : AR_OP_WRITE_DONE;
  a.token = header.token;
  a.dst_port = p.port;
  a.src_domain = GPR_DOMAIN_ADSP;
  a.dst_domain = GPR_DOMAIN_APPS;
  a.src_port = header.dst_port;
  a.address = p.base + uint64_t(slot) * p.period_bytes;
  a.handle = p.handle;
  a.payload_bytes = AR_READ_DONE_BYTES;
  a.data_bytes = p.period_bytes;
  return a;
}

struct Route {
  DpTrainingHpd hpd;
  StreamSession video;
  SleepGate power;
  ArSeq seq{};
  ArPump dma{};
  uint64_t generation = 0;
  bool clocks = false, signal = false, hal = false, speaker = true;
  bool lease = false, open = false, running = false, muted = true;
  bool startAck = true, closeAck = true;
  std::string trace;
  static Route &owner(const ArSeq *s) { return *static_cast<Route *>(s->context); }

  void plug(bool present)
  {
    PortEvent e{};
    e.valid = e.dp = true;
    e.pin = 3;
    e.mux = kMuxDp4;
    e.hpd = present;
    const uint32_t id = hpd.observe(e);
    if (present) {
      CHECK(!video.generation() && power.beginWork());
      DpTrainingTicket ticket(hpd, id);
      ticket.armSleep(power);
      video.begin(ticket);
    }
  }
  bool active(uint64_t g) const { return clocks && signal && video.current(g); }

  bool begin(uint64_t g, const Edid &edid, bool endpoint)
  {
    if (generation || !active(g) || !endpoint || !supports(edid)) return false;
    generation = g;
    hal = true;
    trace += "publish ";
    constexpr unsigned frames = 480;  // 10 ms at 48 kHz, stereo, 24 in 32
    CHECK(!ar_pump_init(&dma, 0x10000, 11, 91, 4, frames * 2 * 4, 2, 100));
    dma.token_base += uint32_t(g * AR_PUMP_MAX_SLOTS);
    static const ArStep plan[] = {
      {.name = "link", .local = link, .undo_local = release},
      {.name = "graph", .local = create, .undo_local = closeGraph},
      {.name = "start", .local = start, .undo_local = stop},
    };
    ar_seq_init(&seq, plan, 3, 0, 0, 0, this);
    tick();
    return true;
  }

  static int link(const ArSeq *s)
  {
    auto &r = owner(s);
    if (!r.active(r.generation)) return -1;
    r.lease = true;
    r.trace += "sdp ";
    return 0;
  }
  static int create(const ArSeq *s)
  {
    auto &r = owner(s);
    CHECK(r.lease && r.clocks);
    r.open = true;
    r.trace += "open ";
    return 0;
  }
  static int start(const ArSeq *s)
  {
    auto &r = owner(s);
    if (!r.active(r.generation)) return -1;
    if (!r.startAck) return ArLocalPending;
    r.running = true;
    r.speaker = r.muted = false;
    r.trace += "start ";
    return 0;
  }
  static int stop(const ArSeq *s)
  {
    auto &r = owner(s);
    if (!r.muted) { r.muted = true; r.trace += "mute "; }
    if (r.dma.in_flight) return ArLocalPending;
    r.running = false;
    r.trace += "drain stop ";
    return 0;
  }
  static int closeGraph(const ArSeq *s)
  {
    auto &r = owner(s);
    CHECK(!r.running && !r.dma.in_flight);
    if (!r.closeAck) return ArLocalPending;
    r.open = false;
    r.trace += "close ";
    return 0;
  }
  static int release(const ArSeq *s)
  {
    auto &r = owner(s);
    CHECK(!r.open && !r.dma.in_flight && r.clocks);
    r.lease = false;
    r.trace += "off ";
    return 0;
  }
  void tick()
  {
    if (generation && !active(generation) && (seq.state == ArSeqUp || seq.state == ArSeqIdle))
      ar_seq_stop(&seq);
    ar_seq_next_local(&seq);
  }
  bool complete(uint64_t g, const ArAnswer &a)
  {
    // A retiring generation may still owe real DMA. Never accept its
    // completions against a replacement generation's buffer.
    return g && g == generation && ar_pump_done(&dma, &a) == 1;
  }
  bool retire()
  {
    video.revoke();
    tick();
    if (open || running || lease || dma.in_flight || seq.undo_errors) return false;
    if (hal) {
      hal = false;
      speaker = true;
      trace += "withdraw speaker ";
    }
    generation = 0;
    clocks = signal = false;
    trace += "clocks-off ";
    video.drained();
    power.releaseWork();
    return true;
  }
};

static void gating()
{
  Route r;
  r.plug(true);
  const auto g = r.video.generation();
  const auto good = sink(9);
  CHECK(!r.begin(g, good, true));
  r.clocks = true;
  CHECK(!r.begin(g, good, true));
  r.signal = true;
  CHECK(!r.begin(g + 1, good, true) && !r.begin(g, good, false));
  CHECK(!r.begin(g, sink(0), true) && !r.begin(g, sink(17), true));
  CHECK(!r.hal && !r.open && !r.lease && r.speaker && r.retire());
}

static void lossDuringStart()
{
  Route r;
  r.plug(true);
  r.clocks = r.signal = true;
  r.startAck = false;
  CHECK(r.begin(r.video.generation(), sink(9), true) && !r.running && r.open);
  r.plug(false);
  r.startAck = true;
  r.tick();
  CHECK(!r.running && !r.open && !r.lease && r.speaker && r.clocks);
  CHECK(r.retire() && !r.hal && !r.dma.sent && r.trace.find("start ") == std::string::npos);
}

static void duplex()
{
  ArPump mic{};
  CHECK(!ar_pump_init_capture(&mic, 0x30000, 17, 81, 4, 1920, 2, 100));
  Route r;
  ArAnswer old{};
  uint64_t previous = 0;
  for (unsigned cycle = 0; cycle < 3; ++cycle) {
    r.trace.clear();
    r.plug(true);
    r.clocks = r.signal = true;
    const auto g = r.video.generation();
    CHECK(g != previous && r.begin(g, sink(9), true));
    CHECK(!r.begin(g, sink(9), true) && r.running && !r.muted && !r.speaker);
    const auto a = submit(r.dma), b = submit(r.dma), capture = submit(mic);
    CHECK(ar_pump_free_slot(&r.dma) < 0 && !r.complete(g, capture));
    if (previous) CHECK(!r.complete(previous, old) && old.token != a.token && r.dma.in_flight == 2);
    if (cycle == 0) r.video.revoke();  // mode switch
    if (cycle == 1) CHECK(r.power.suspend());
    if (cycle == 2) r.plug(false);
    CHECK(!r.video.current(g) && !r.retire() && r.muted && r.clocks && r.lease);
    CHECK(r.complete(g, b) && !r.retire() && r.dma.in_flight == 1);
    CHECK(ar_pump_done(&mic, &capture) == 1 && !mic.errors);
    r.closeAck = false;
    CHECK(r.complete(g, a) && !r.retire() && r.open && r.clocks);
    CHECK(!r.power.mayFreeze());
    r.closeAck = true;
    CHECK(r.retire() && !r.dma.in_flight && !r.hal && r.speaker && !r.clocks);
    CHECK(r.trace == "publish sdp open start mute drain stop close off withdraw speaker clocks-off ");
    CHECK(!r.complete(g, a) && r.power.mayFreeze());
    if (cycle == 1) {
      CHECK(r.power.takeAck());
      r.power.resume();
    }
    old = a;
    previous = g;
  }
  CHECK(mic.returned == 3 && !mic.in_flight);
}

int main()
{
  capability();
  gating();
  lossDuringStart();
  duplex();
  std::puts("dp_sound_host: 4 model groups passed");
}
