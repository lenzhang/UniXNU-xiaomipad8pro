// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Two live native decoder sessions on one modelled core (video-multi b/2 and b/3): two real SelfTest state machines with
// the aerial H5 Main10 3840x2176 layout (PSC N 6 / reorder 4, the 684 MiB WP4 layout) placed by ArenaIova through one
// resident core, the second straddling 0xC0000000; interleaved FBDs read by either worker reach the right owner (the
// ResponseDispatcher's routing, with its wake hook); independent closes; late packets after the CLOSE ack and after a
// detach dropped as stale; one session's malformed FBD read by the other errors only its owner; a firmware system error
// still quarantines the core (both arenas held, leases Poisoned, limit 0). Admission (video-multi c): the IOVA aperture
// admits 8 AVC 1080p or 10 HEVC8 1080p or two 4K (the third refused with no MMIO write and no change to the two), the
// 16-slot bound refuses the 17th open with -16 while a shrunk layout proves the aperture could hold more, and the
// iris_get_mbpf style load check (codec::sessionMbpf/sessionMbps, the exact helpers PianoVideo.cpp's native_prepare
// calls) admits 8x 4K30 with the 9th refused by MBPF and 4x 4K60 with the 5th refused by MBPS alone; an unknown stream
// rate counts as DEFAULT_FPS as Linux does. The kernel's entry points are built, not host-run.
#include <stdio.h>   // snprintf: VideoBringup.h's includer declares it
#include "../VideoBringup.h"
#include "../VideoEncodeSession.h"
#include "../VideoStreamState.h"
#include "../VideoSession.h"
#include "RamModel.h"
#include "../vt/PianoVideoCodec.h"
#include <CommonCrypto/CommonDigest.h>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>


using namespace pianovideo;
using namespace pianovideo::session;

namespace {
unsigned failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
constexpr uint64_t kXnuDramBase = testram::kWindowStretch;   // the model's hole-free window stretch (page arithmetic only)
using Phase = stream::Owner::Phase;

// --------------------------------------------------------------------------------------------------------- the session peer
// The plain polled Hw: no IRIS line in this model, so vidirq falls back to one sleepMs step per wait (the wait's own
// bound stays the rule; a routed error ends the wait before any step runs).
struct Hw {
  uint64_t clock = 0;
  unsigned cacheTransfers = 0;
  std::string log;
  void barrier() {}
  void sleepMs(unsigned n) { clock += uint64_t(n) * 1000; }
  uint64_t nowUs() const { return clock; }
  void stage(int, const char *) {}
  void cleanToPoc(const void *, uint64_t) { ++cacheTransfers; }
  void invalidateFromPoc(const void *, uint64_t) {}
  void hashActive(const volatile uint8_t *base, char hash[65])
  {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    activeRows(base, [&](const uint8_t *p, unsigned n) { CC_SHA256_Update(&ctx, p, n); });
    uint8_t h[32];
    CC_SHA256_Final(h, &ctx);
    hexDigest(h, hash);
  }
  void note(const char *fmt, ...)
  {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    log += "PianoVideo: ";
    log += b;
    log += '\n';
    if (std::getenv("VIDEO_SESSION_ECHO")) std::printf("PianoVideo: %s\n", b);
  }
};
struct Ops {
  bool fault = false, watchdog = false;
  uint32_t rd(uint64_t pa) { return pa == kIris + kWrapperIntrStatus ? (watchdog ? 8 : 0) : (fault && (pa & 4095) == vsmmu::kFsr ? 2 : 0); }
};

// One session's firmware state: its own PSC fields, RAW queue history, release count, stops and closes. The scripted
// hevc Main10 4K profile the SelfTest drives: coded 3840x2160 (adopted from the 2176 layout), crop 0/0, depth 10,
// profile 2, level 11, tier 1, firmware minimum N 6.
struct SessionState {
  uint32_t sid = 0;
  bool opened = false, input = false, raw = false, resumed = false, late = false, encoding = false;
  unsigned inputCount = 0, dpbs = 0, releaseCount = 0, stops = 0, closes = 0;
  uint64_t token = kTimestamp;                 // the token of this session's most recent ETB: the FBD must own it
  uint32_t base = kArenaBase, bytes = 0;       // this session's placed IOVA range, bound after the core prepares it
  volatile uint8_t *arena = nullptr;           // its real CPU alias (the AU copy is read back here)
  uint32_t depth = 10, firmwareMinimum = 6, hevcPicture = 1;
  uint32_t startRefusal = 0;                   // the firmware flag word START port 1 is answered with (0: accepted)
  std::vector<uint32_t> refuseProperties;      // property writes answered with a payload-less SESSION_ERROR echo (no 0x0400000x)
  uint32_t fbdIovaSkew = 0;                    // added to the iova every FBD of this session echoes (0: the registered one)
  HevcGeometry hg;                             // the geometry the session's PSC adopts: the FBD/DPB sizes it proves
  std::vector<uint8_t> expectedInput = std::vector<uint8_t>(kAccessUnit, kAccessUnit + sizeof kAccessUnit);
  std::vector<std::vector<uint32_t>> raws, pendingReleases;
  std::vector<std::vector<uint32_t>> properties, subscriptions;
  std::vector<uint32_t> comvCounts;
};

// The scripted firmware for both sessions on the core's shared queues. Every command is dispatched by its header
// session id (the OPEN's id arrives in its payload, its header being 0), every reply carries the owning session id in
// its header — the same rule iris_hfi_gen2_response.c states and the ResponseDispatcher implements.
struct DualPeer {
  hfi::Mem mem;                                // the core's queues, shared by both sessions
  Hw hw;
  Ops ops;
  vsmmu::Plan plan;
  hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords] = {}, rx[hfi::kBufferWords] = {};
  struct { volatile uint8_t *arena = nullptr; bool mixedArena = false; } dma;
  struct { uint32_t fsr = 0; } rep;
  unsigned watchdogSamples = 0, watchdogSeen = 0, rxEvents = 0;
  int coreFault = 0;
  void quarantine(int rc) { coreFault = rc; }
  SessionState a, b;
  DualPeer(hfi::Mem coreMem, const vsmmu::Plan &corePlan) : mem(coreMem), plan(corePlan) {}
  SessionState *stateFor(uint32_t sid) { return sid == a.sid ? &a : sid == b.sid ? &b : nullptr; }
  void bind(SessionState &st, uint32_t sid, const SessionMemory &m)
  {
    st.sid = sid;
    st.base = m.layout.base;
    st.bytes = m.layout.arenaBytes();
    st.arena = m.arena.arena;
    assert(st.hg.configure(3840, 2160, 10));   // the geometry the session's PSC adopts
  }
  static std::vector<uint32_t> packet(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const std::vector<uint32_t> &v = {})
  {
    std::vector<uint32_t> p = {uint32_t(32 + 4 * v.size()), type, flags, payload, port, 0xeeee, 0, 0};
    p.insert(p.end(), v.begin(), v.end());
    return p;
  }
  void reply(std::vector<std::vector<uint32_t>> packets, uint32_t sid)
  {
    std::vector<uint32_t> h = {32, sid, 0xdddd, 0, 0, 0, 0, uint32_t(packets.size())};
    for (const auto &p : packets)
      h.insert(h.end(), p.begin(), p.end());
    h[0] = uint32_t(4 * h.size());
    CHECK(hfi::write(mem, hfi::kMsgq, h.data(), h[0], [] {}) == 0);
  }
  // The FBD for one queued RAW of this session, owning the given token, and its picture type.
  void postFbd(SessionState &st, uint64_t token)
  {
    auto raw = st.raws.back();
    raw[7] = (st.hevcPicture & 0x40) ? 0 : st.hg.raw;
    raw[8] = uint32_t(token);
    raw[9] = uint32_t(token >> 32);
    raw[10] = 0;
    raw[2] += st.fbdIovaSkew;   // REA-vp9-two-session-buffer: a buffer answer that is not the registered buffer
    reply({packet(0x01000009, 0, 2, 5, raw), packet(0x03000162, 0, 2, 1, {st.hevcPicture})}, st.sid);
  }
  // A complete picture completion posted for a session that has closed: the stale evidence the dispatcher must drop.
  void postLate(uint32_t sid)
  {
    if (SessionState *st = stateFor(sid)) postFbd(*st, st->token);
  }
  void encodeCommand(SessionState &st, const uint32_t *p)
  {
    const uint32_t type = p[1], port = p[4];
    if (type == Start || type == Stop || type == Close) {
      if (type == Stop) ++st.stops;
      if (type == Close) ++st.closes;
      reply({packet(type, kHfiFwSuccess, port, 0)}, st.sid);
      return;
    }
    if (type != Buffers) return;
    std::vector<uint32_t> v(p + 8, p + 24);
    CHECK(p[0] == 96 && v[2] >= st.base && uint64_t(v[2]) + v[5] <= uint64_t(st.base) + st.bytes);
    if (v[0] == enc::BufBitstream) st.raws.push_back(v);
    if (v[0] != enc::BufRaw) return;
    const auto *source = st.arena + (v[2] - st.base);
    CHECK(!st.raws.empty() && v[7] && source[0] == 0x70 && source[v[7] - 1] == 0x70);
    ++st.inputCount;
    auto out = st.raws.front();
    st.raws.erase(st.raws.begin());
    constexpr uint8_t AnnexB[] = {0, 0, 0, 1, 0x65, 0xab};
    for (unsigned i = 0; i < sizeof AnnexB; ++i) st.arena[out[2] - st.base + i] = AnnexB[i];
    out[7] = sizeof AnnexB;
    out[8] = v[8];
    out[9] = v[9];
    reply({packet(Buffers, kHfiFwSuccess, enc::PortRaw, 5, v),
           packet(enc::PropPictureType, 0, enc::PortBitstream, 1, {enc::PictureIdr}),
           packet(Buffers, kHfiFwSuccess, enc::PortBitstream, 5, out)}, st.sid);
  }
  void packetTrace(const char *, unsigned, const uint32_t *, unsigned) {}
  void drainDebug() {}
  int send(unsigned bytes, const char *)
  {
    CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
    uint32_t data[hfi::kBufferWords], size = 0;
    CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &size, [] {}) == 0);
    if (data[7] == 2 && data[9] == 0x0300000a) {
      CHECK(!data[1] && size == 104 && !data[16] && data[18] == 0x0300000b && data[25] == 0xb);
      return 0;
    }
    CHECK(size == bytes && data[7] == 1 && data[0] == bytes);
    const uint32_t *p = data + 8;
    const uint32_t type = p[1], flags = p[2], port = p[4], payload = p[3];
    if (type == 0x01000003) {   // OPEN: header 0, the session id in the payload
      CHECK(!data[1] && port == 0 && flags == 3 && payload == 1 && p[8] != 0);
      SessionState *st = stateFor(p[8]);
      CHECK(st && !st->opened);
      st->opened = true;
      if (st->encoding) reply({packet(Open, kHfiFwSuccess, 0, 0)}, st->sid);
      return 0;
    }
    SessionState *st = stateFor(data[1]);
    CHECK(st && st->opened);
    if (st->encoding) {
      encodeCommand(*st, p);
      return 0;
    }
    if (type == 0x01000005) {
      CHECK(flags == 3 && payload == 0);
      if (port == 1 && st->startRefusal) {   // REA-av1-start-refused: the command echo and the 0x00001009 sub-packet, both flagged
        reply({packet(type, st->startRefusal, 1, 0), packet(0x00001009, st->startRefusal, 1, 0)}, st->sid);
        return 0;
      }
      if (port == 1)
        st->input = true;
      else
        st->raw = true;
      return 0;
    }
    if (type == 0x01000008) {
      CHECK(port == 1 && flags == 3 && payload == 1 && p[8] == 0x0100000c);
      CHECK(st->releaseCount == 4u);   // the four scratch generations released before the settings resume
      st->resumed = true;
      for (const auto &release : st->pendingReleases)
        reply({packet(0x01000009, 0, 1, 5, release)}, st->sid);
      st->pendingReleases.clear();
      return 0;
    }
    if (type == 0x03000193)
      st->comvCounts.push_back(p[8]);
    if (type == 0x01000009) {
      CHECK(payload == 5 && p[0] == 96);
      std::vector<uint32_t> v(p + 8, p + 24);
      CHECK((v[10] & 0x200) != 0 && v[3] == 0 && v[4] == 0 && v[6] == 0);
      CHECK(v[2] >= st->base && uint64_t(v[2]) + v[5] <= uint64_t(st->base) + st->bytes);   // inside this session's IOVA
      const uint32_t bt = v[0];
      if (v[10] & 1) {
        CHECK(flags == 3);
        ++st->releaseCount;
        v[10] = 1;
        st->pendingReleases.push_back(v);
        return 0;
      }
      CHECK(flags == 1);
      if (bt == 6) {
        CHECK(st->raw && st->resumed && v[5] == st->hg.dpb);
        ++st->dpbs;
      }
      if (bt == 2) {
        CHECK(st->raw && st->resumed && v[5] == st->hg.raw && v[7] == 0);
        st->raws.push_back(v);
        // the first AU decodes once the output minimum is queued; its FBD owns the ETB's token.
        if (st->inputCount == 1 && st->raws.size() == st->firmwareMinimum) postFbd(*st, st->token);
      }
      if (bt == 1) {
        CHECK(st->input && v[5] == kInputBytes && v[7] == st->expectedInput.size());
        CHECK(std::memcmp(const_cast<const uint8_t *>(st->arena) + (v[2] - st->base), st->expectedInput.data(), st->expectedInput.size()) == 0);
        st->token = uint64_t(v[8]) | uint64_t(v[9]) << 32;   // the ETB's token, read from the command
        ++st->inputCount;
        v[7] = 0;
        v[8] = v[9] = 0;
        v[10] = 0;
        reply({packet(type, 0, 1, 5, v)}, st->sid);   // the EBD: the input slot is free again
        if (st->inputCount == 1)
          // the first SETTINGS_CHANGE answer: only HEVC PSC fields and firmware N, the 4K10 profile the session expects.
          reply({packet(0x0100000c, 0, 1, 0), packet(0x03000103, 0, 1, 1, {(st->hg.width << 16) | st->hg.height}),
                 packet(0x03000105, 0, 1, 13, {0, 0}), packet(0x0300010f, 0, 1, 1, {(st->depth << 16) | st->depth}),
                 packet(0x03000124, 0, 1, 1, {st->firmwareMinimum}), packet(0x03000107, 0, 1, 9, {2}),
                 packet(0x03000108, 0, 1, 9, {11}), packet(kHevcTier, 0, 1, 9, {1}),
                 packet(0x03000155, 0, 1, 10, {0x14000003})}, st->sid);
        else
          // a later AU: EBD only (no second SETTINGS_CHANGE), then the picture in the RAW queued behind the release.
          postFbd(*st, st->token);
        return 0;
      }
      return 0;
    }
    if (type == 0x01000006) {
      CHECK(flags == 7);
      ++st->stops;
      reply({packet(type, 1, port, 0)}, st->sid);
      return 0;
    }
    if (type == 0x01000004) {
      CHECK(flags == 7 && !port);
      ++st->closes;
      reply({packet(type, 1, 0, 0)}, st->sid);
      if (st->late) postFbd(*st, st->token);   // the late picture after the CLOSE ack
      return 0;
    }
    if (type == 0x0100000b) {
      CHECK(flags == 3 && payload == 11 && (p[8] == 1 || p[8] == 2));
      st->subscriptions.emplace_back(p + 8, p + p[0] / 4);
    } else {
      CHECK(type > 0x03000000 && type < 0x03ffffff);
      if (type == 0x0300010a && flags == 3) {
        auto ack = packet(type, 1, 0, 0);
        ack[5] = p[5];
        reply({ack}, st->sid);
      } else CHECK(flags == 0);
      for (const uint32_t refused : st->refuseProperties)
        if (refused == type) {
          auto echo = packet(type, kHfiFwSessionError, port, 0);
          echo[5] = p[5];
          reply({echo}, st->sid);
        }
      st->properties.push_back({type, port, payload, p[8], p[0] >= 40 ? p[9] : 0, p[0] >= 44 ? p[10] : 0, p[0] >= 48 ? p[11] : 0});
    }
    return 0;
  }
};
// ------------------------------------------------------------------------------------- two real arenas on one modelled core
// The core's Hw: a recording bank (every TLB sync copies the cleaned table into the device's view), real CPU arenas so the
// SelfTest's AU copy is the same bytes the peer reads back (mixed=false: no cache maintenance, the transfers counter stays
// 0), and a write counter that proves an IOVA refusal touches no MMIO at all.
struct Backing {
  std::vector<uint64_t> pages;
  std::vector<uint8_t> cpu;
};
struct TwoHw {
  void barrier() {}
  uint64_t clock = 0;
  volatile uint32_t mmWords_[PIANO_MM_WORDS] = {};
  volatile uint32_t mmLock_ = 0;
  volatile uint32_t *mmWords() { return mmWords_; }
  volatile uint32_t *mmLock() { return &mmLock_; }
  int rpmhVote(const piano_rpmh_cmd *, unsigned) { return 0; }
  int scmRemoteState(uint32_t) { return 0; }
  void stage(int, const char *) {}
  void sleepMs(unsigned n) { clock += uint64_t(n) * 1000; }
  uint64_t nowUs() const { return clock; }
  std::map<uint64_t, uint32_t> registers;
  std::vector<uint64_t> cleanTable, deviceTable;
  uint64_t bank = 0;
  unsigned writes = 0, bankSyncs = 0, globalSyncs = 0, arenaAllocs = 0, arenaFrees = 0;
  uint32_t rd(uint64_t pa) {
    const auto it = registers.find(pa);
    return it == registers.end() ? 0 : it->second;
  }
  void wr(uint64_t pa, uint32_t value) {
    ++writes;
    if (pa == bank + vsmmu::kTlbiAll || pa == kSmmu + vsmmu::kTlbiAllNsnh) return;
    if (pa == bank + vsmmu::kTlbSync) {
      assert(!cleanTable.empty());
      ++bankSyncs;
    } else if (pa == kSmmu + vsmmu::kTlbGsync) {
      assert(bankSyncs > globalSyncs);
      deviceTable = cleanTable;
      ++globalSyncs;
    } else {
      registers[pa] = value;
    }
  }
  void cleanToPoc(const uint64_t *p, size_t bytes) { cleanTable.assign(p, p + bytes / sizeof(*p)); }
  bool dmaAlloc(Dma &) { std::abort(); }   // UC and tables stay resident in this fixture
  void dmaFree(Dma &) { std::abort(); }
  void reclaimArenaMemory(uint32_t) { std::abort(); }
  uint32_t refusedIova = 0;   // k27 0139: the address-space refusals prepareSession counts
  void noteRefusedIova(uint32_t bytes) { refusedIova += bytes; }
  // Each session gets its own page list (window pages of a range of its own, 768 MiB apart) and its own real CPU backing:
  // the arena alias is the bytes the session writes and the scripted firmware reads back through the same address.
  bool arenaAlloc(SessionArena &a, const Dma &, uint32_t bytes, const session::Layout &) {
    assert(!a.arena && !a.arenaPages && !a.arenaBytes);
    auto *backing = new Backing();
    backing->pages.resize(bytes / 4096);
    for (unsigned i = 0; i < backing->pages.size(); ++i)
      backing->pages[i] = kXnuDramBase + 0x10000000ull + arenaAllocs * 0x30000000ull + i * 4096ull;
    backing->cpu.assign(bytes, 0);
    a.arenaPages = backing->pages.data();
    a.owner = backing;
    a.arena = reinterpret_cast<volatile uint8_t *>(backing->cpu.data());
    a.arenaBytes = bytes;
    a.mixed = false;
    ++arenaAllocs;
    return true;
  }
  void arenaFree(SessionArena &a, bool) {
    ++arenaFrees;
    delete static_cast<Backing *>(a.owner);
    a = SessionArena{};
  }
  void delayUs(uint32_t) {}
  void note(const char *, ...) {}
};

struct Core {
  TwoHw hw;
  Bringup<TwoHw> core{hw};
  std::vector<uint64_t> words;
  std::vector<uint32_t> queues;
  Core() : words(vsmmu::kMaxSessionTablePages * 512), queues(kUcBytes / 4) {
    core.dmaHeld = core.firstHfi = core.fst.loaded = true;
    auto &p = core.pst;
    p.on = p.railsUp = p.busOn = p.axi0 = p.axi1 = true;
    p.ctrlGdsc = p.ctrlFreerun = p.ctrlClk = p.codecGdsc = p.codecFreerun = p.codecClk = true;
    for (unsigned i = 0; i < vsmmu::kUcPages; ++i) core.dma.pages[i] = kXnuDramBase + i * 4096;
    core.dma.scratch = kXnuDramBase + 0x3000000;
    core.tables = {words.data(), kXnuDramBase + 0x2000000, vsmmu::kMaxSessionTablePages};
    assert(vsmmu::build(core.tables, core.dma.pages, vsmmu::kUcPages, core.dma.scratch));
    core.mem.uc = queues.data();
    hfi::initQueues(core.mem);
    hw.registers = {{kSmmu + vsmmu::kIdr0, vsmmu::kIdr0S1ts | 8},
                    {kSmmu + vsmmu::kIdr1, 0x60000008},
                    {kSmmu + vsmmu::kIdr2, vsmmu::kIdr2Ptfs4k | (2 << 4)},
                    {kSmmu + vsmmu::smrOffset(0), 0x80000800},
                    {kSmmu + 128 * 4096 + vsmmu::kSctlr, vsmmu::kSctlrM}};
    core.plan = vsmmu::plan([&](uint32_t off) { return hw.rd(kSmmu + off); });
    assert(!core.plan.error);
    hw.bank = kSmmu + core.plan.cb();
    hw.cleanToPoc(words.data(), words.size() * sizeof(words[0]));   // apply's own syncs see the built table
    assert(!vsmmu::apply(core.plan, core.tables.pa, core.ops, core.routed));
  }
  // What the firmware reaches for every page of a session's arena: its own page where the layout maps one, a fault (0)
  // elsewhere; and the device's table is the last synchronized one.
  bool translated(const SessionMemory &s) const {
    const unsigned count = s.arena.arenaBytes / 4096;
    for (unsigned i = 0; i < count; ++i)
      if (vsmmu::walk(core.tables, s.layout.base + 4096 * i) != (s.layout.mapped(i) ? s.arena.arenaPages[i] : 0)) return false;
    return hw.deviceTable == hw.cleanTable;
  }
  bool ucIntact() const {
    for (unsigned i = 0; i < vsmmu::kWindowPages; ++i)
      if (vsmmu::walk(core.tables, kIovaBase + 4096 * i) != (i < vsmmu::kUcPages ? core.dma.pages[i] : core.dma.scratch)) return false;
    return true;
  }
};

// One session's own selection and arena (SessionMemory), as PianoVideo.cpp's NativeOwner: the H5 Main10 3840x2176 aerial
// unless the case shrinks the layout. The core holds no per-session codec field.
struct Session {
  SessionMemory mem;
  Session(uint32_t codedWidth, uint32_t codedHeight, bool hevc, uint32_t bitdepth) {
    mem.selection.hevc = hevc;
    mem.selection.bitdepth = bitdepth;
    mem.selection.avcWidth = codedWidth;
    mem.selection.avcHeight = codedHeight;
  }
};
using Slots = stream::NativeSlots<Session>;

// The 4K10 session the SelfTest drives: the 3840x2176 layout placed by ArenaIova, the PSC the aerial proves (Main10
// profile 2, level 11, tier 1, firmware N 6) seeded so the first PSC request carries every field the peer confirms.
static void configure4K(SelfTest<DualPeer> &tx, uint32_t sid, Session &s)
{
  tx.streaming = true;
  tx.sessionId = sid;
  tx.activeWidth = 3840;
  tx.activeHeight = 2160;
  tx.expectedDepth = 10;
  tx.expectedProfile = 2;
  tx.expectedLevel = 11;
  tx.expectedTier = 1;
  tx.psc.resolution = (3840u << 16) | 2160u;
  tx.psc.depth = 0x000a000a;
  tx.psc.profile = 2;
  tx.psc.level = 11;
  tx.psc.tier = 1;
  tx.psc.n = 10;
  tx.psc.returned = 0x7ae;
  tx.initialPsc = tx.psc;
  tx.accessUnit = nullptr;
  tx.accessUnitBytes = 0;
  tx.backing = &s.mem.arena;   // this session's own arena, never the core's
}

// The protocol shape every 4K10 session must show: the HEVC-only input config, the RAW-port stride pair, the tier, no
// CODED_FRAMES/POC anywhere in the properties or subscriptions, and the four subscriptions.
static void checkProtocol(const SessionState &st)
{
  bool codec = false, format = false, stride = false, tier = false;
  for (const auto &v : st.properties) {
    if (v[0] == 0x03000100) codec = v[3] == 3 && v[2] == 9;
    if (v[0] == 0x03000101) format = v[3] == 3;
    if (v[0] == 0x03000104) stride = v[3] == ((st.hg.stride / 2) << 16 | st.hg.scanlines);
    if (v[0] == kHevcTier) tier = true;
    CHECK(v[0] != 0x03000120 && v[0] != 0x03000128);
  }
  CHECK(codec && format && stride && tier);
  for (const auto &v : st.subscriptions)
    for (unsigned i = 1; i < v.size(); ++i)
      CHECK(v[i] != 0x03000120 && v[i] != 0x03000128);
  CHECK(st.subscriptions.size() == 4);
}
// ------------------------------------------------------------------------------- two live sessions, one core, one dispatcher
// Both OPEN/PSC/decode; interleaved FBDs read by either worker reach the right owner (routing, with its wake hook);
// independent closes; the late completion after the CLOSE ack and after a detach is dropped as stale; a malformed FBD
// for B read by A errors only B (and ends B's own wait early); a session-local error does not charge the core.
static void twoSessionTests()
{
  Core core;
  Session A(3840, 2176, true, 10), B(3840, 2176, true, 10);
  CHECK(core.core.prepareResidentSession(A.mem) == kOk);
  CHECK(A.mem.layout.bytes == 716914688u && A.mem.layout.arenaBytes() == 717225984u && A.mem.layout.base == kArenaBase);
  CHECK(core.core.prepareResidentSession(B.mem) == kOk);
  CHECK(B.mem.layout.base == A.mem.layout.base + A.mem.layout.arenaBytes() && B.mem.layout.base < 0xc0000000u &&
        B.mem.layout.base + B.mem.layout.arenaBytes() > 0xc0000000u);   // the second straddles 0xC0000000
  CHECK(A.mem.arena.arena != B.mem.arena.arena && A.mem.arena.arenaPages != B.mem.arena.arenaPages && A.mem.arena.owner != B.mem.arena.owner);
  CHECK(core.hw.arenaAllocs == 2 && !core.core.sessionRefused && core.translated(A.mem) && core.translated(B.mem) && core.ucIntact());

  Slots slots;   // the firmware's max_session_count admits both opens with no host-side hook
  unsigned phase = 0;
  uint32_t sidA = 0, sidB = 0;
  CHECK(slots.limit == 16 && slots.sessionLimit() == 16 && slots.acquire(&sidA, &phase) == 0 && slots.acquire(&sidB, &phase) == 0);
  CHECK(sidA == 0x56360001u && sidB == 0x56360002u && slots.find(sidA) == 0 && slots.find(sidB) == 1 && slots.live() == 2);
  const int slotA = slots.find(sidA), slotB = slots.find(sidB);
  slots.owner[slotA] = &A;
  slots.owner[slotB] = &B;
  CHECK(slots.ownerOf(sidA) == &A && slots.ownerOf(sidB) == &B && &slots.ownerOf(sidA)->mem != &slots.ownerOf(sidB)->mem);
  CHECK(slots.ownerOf(sidA)->mem.arena.arena != slots.ownerOf(sidB)->mem.arena.arena);

  DualPeer peer(core.core.mem, core.core.plan);
  peer.bind(peer.a, sidA, A.mem);
  peer.bind(peer.b, sidB, B.mem);
  SelfTest<DualPeer> txA(peer, A.mem.layout), txB(peer, B.mem.layout);
  configure4K(txA, sidA, A);
  configure4K(txB, sidB, B);
  CHECK(slots.lease[slotA].start(sidA) && slots.lease[slotB].start(sidB));   // both leases Running, as the kernel opens them
  ResponseDispatcher<DualPeer> dispatcher;
  unsigned wakes = 0;
  dispatcher.wake = [](void *c) { ++*static_cast<unsigned *>(c); };
  dispatcher.wakeContext = &wakes;
  CHECK(dispatcher.attach(slotA, txA) && dispatcher.attach(slotB, txB));

  // Both sessions prepare on the core's shared queues; the stage ack a sibling read is routed to its owner.
  // Each session's own stage confirmation is answered by its own wait (the 4K stage confirms), so the prepare leaves
  // nothing foreign on the queue: no routing, no wake, no stale.
  CHECK(txA.prepareInput() == 0 && txB.prepareInput() == 0);
  CHECK(txA.pump() == 0);
  CHECK(txB.pump() == 0);
  CHECK(wakes == 0 && dispatcher.stale == 0);
  peer.hw.clock += 10000000;
  CHECK(txA.pump() == 0 && txA.deadline == UINT64_MAX && txB.pump() == 0 && txB.deadline == UINT64_MAX);
  CHECK(txA.nativeInput(sidA, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(txB.nativeInput(sidB, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(txA.transaction() == 0 && txB.transaction() == 0);   // both PSCs adopt the aerial 3840x2160 geometry
  CHECK(txA.pump() == 0);   // both first pictures arrive; B's FBD is routed by A's worker
  CHECK(txB.pump() == 0);
  CHECK(wakes == 2 && dispatcher.stale == 0);
  CHECK(txA.psc.n == 6 && txA.psc.returned == 0x7ae && txB.psc.n == 6 && txB.psc.returned == 0x7ae);
  CHECK(txA.r.psc == 1 && txB.r.psc == 1 && txA.r.decoded == 1 && txB.r.decoded == 1);
  CHECK(txA.r.error == 0 && txB.r.error == 0 && txA.ledger.pending == 1 && txB.ledger.pending == 1);
  CHECK(peer.a.releaseCount == 4 && peer.b.releaseCount == 4);
  CHECK(peer.a.dpbs == 6 && peer.b.dpbs == 6 && peer.a.raws.size() == 6 && peer.b.raws.size() == 6);
  CHECK(peer.a.comvCounts == std::vector<uint32_t>({4, 6}) && peer.b.comvCounts == std::vector<uint32_t>({4, 6}));
  CHECK(peer.a.inputCount == 1 && peer.b.inputCount == 1);
  CHECK(peer.hw.cacheTransfers == 0);   // real CPU arenas: the barrier path, never cache maintenance
  checkProtocol(peer.a);
  checkProtocol(peer.b);
  CHECK(peer.hw.log.find("V6 persistent OPEN ready session 56360001") != std::string::npos);
  CHECK(peer.hw.log.find("V6 persistent OPEN ready session 56360002") != std::string::npos);
  static const char kObservedPsc[] = "V9 HEVC PSC observed port 1 returned 000007ae res 0f000870 crop 00000000/00000000 depth 000a000a N 6 profile 2 level 11 tier 1 expected 10/2/11/1";
  const auto observed = peer.hw.log.find(kObservedPsc);
  CHECK(observed != std::string::npos && peer.hw.log.find(kObservedPsc, observed + 1) != std::string::npos);   // the aerial line once per session

  SelfTest<DualPeer>::OutputFrame out;
  CHECK(txA.popOutput(out) && out.index == 5 && out.token == kTimestamp && out.bytes == peer.a.hg.raw);
  CHECK(txA.releaseOutput(out.index, out.token) == 0 && txA.ledger.pending == 0 && txA.ledger.loansEmpty());
  CHECK(txB.popOutput(out) && out.index == 5 && out.token == kTimestamp && out.bytes == peer.b.hg.raw);
  CHECK(txB.releaseOutput(out.index, out.token) == 0 && txB.ledger.pending == 0 && txB.ledger.loansEmpty());
  CHECK(peer.a.raws.size() == 7 && peer.b.raws.size() == 7);   // both RAW slots requeued for the next picture

  // A second AU on each session: A's worker reads four interleaved messages and routes B's pair to its owner.
  const uint64_t tA2 = kTimestamp + 1000000, tB2 = kTimestamp + 2000000;
  CHECK(txA.streamSubmit(kAccessUnit, sizeof kAccessUnit, tA2) == 0);
  CHECK(txB.streamSubmit(kAccessUnit, sizeof kAccessUnit, tB2) == 0);
  CHECK(txA.pump() == 0);
  CHECK(txB.pump() == 0 && txB.r.error == 0 && !txB.routedError && dispatcher.stale == 0);
  CHECK(txA.r.decoded == 2 && txB.r.decoded == 2 && peer.a.inputCount == 2 && peer.b.inputCount == 2);
  CHECK(wakes == 4);
  CHECK(txA.popOutput(out) && out.index == 5 && out.token == tA2 && out.bytes == peer.a.hg.raw);
  CHECK(txA.releaseOutput(out.index, out.token) == 0 && txA.ledger.inputsEmpty());
  CHECK(txB.popOutput(out) && out.index == 5 && out.token == tB2 && out.bytes == peer.b.hg.raw);
  CHECK(txB.releaseOutput(out.index, out.token) == 0 && txB.ledger.inputsEmpty());
  CHECK(peer.a.raws.size() == 8 && peer.b.raws.size() == 8);

  // A third AU with B submitting first: B's worker now reads both sessions' packets and routes A's pair to its owner.
  const uint64_t tA3 = kTimestamp + 3000000, tB3 = kTimestamp + 4000000;
  CHECK(txB.streamSubmit(kAccessUnit, sizeof kAccessUnit, tB3) == 0);
  CHECK(txA.streamSubmit(kAccessUnit, sizeof kAccessUnit, tA3) == 0);
  CHECK(txB.pump() == 0);
  CHECK(txA.pump() == 0 && txA.r.error == 0 && !txA.routedError);
  CHECK(txA.r.decoded == 3 && txB.r.decoded == 3 && peer.a.inputCount == 3 && peer.b.inputCount == 3);
  CHECK(wakes == 6);
  CHECK(txA.popOutput(out) && out.token == tA3);
  CHECK(txA.releaseOutput(out.index, out.token) == 0 && txA.ledger.loansEmpty());
  CHECK(txB.popOutput(out) && out.token == tB3);
  CHECK(txB.releaseOutput(out.index, out.token) == 0 && txB.ledger.loansEmpty());
  CHECK(peer.a.raws.size() == 9 && peer.b.raws.size() == 9);

  // B's malformed FBD (a token its ledger does not hold) read by A's worker: the error stays with B, never with A.
  peer.postFbd(peer.b, 0xdeadbeefull);
  CHECK(txA.pump() == 0);
  CHECK(txA.r.error == 0 && !txA.routedError && txA.r.decoded == 3);
  CHECK(txB.r.error == kErrHfi && txB.routedError && txB.r.errorType == Buffers && txB.r.errorPort == 2);
  CHECK(wakes == 7);
  CHECK(!stream::leaseRecoverable(kErrHfi, kErrHfi, 0x01000009, false, false, 0, false, kOk));   // a completion fail: the kernel poisons
  const uint64_t routedClock = peer.hw.clock;
  CHECK(txB.wait([] { return false; }, 1000) == kErrHfi);   // a routed error ends B's own wait, not the remaining budget
  CHECK(peer.hw.clock == routedClock);   // the early return runs before any poll step
  CHECK(!txB.routedError);   // consumed by the wait
  CHECK(txB.shutdown() == 0);   // B confirms STOP/CLOSE despite its own session-local error
  CHECK(peer.b.stops == 2 && peer.b.closes == 1 && txB.r.closed && !txB.r.close && txB.r.error == kErrHfi);
  CHECK(txA.r.error == 0 && txA.r.decoded == 3);   // A is untouched by its sibling's error

  // A closes independently; its late completion after the CLOSE ack is evidence the dispatcher drops as stale.
  peer.a.late = true;
  CHECK(txA.shutdown() == 0);
  CHECK(peer.a.stops == 2 && peer.a.closes == 1 && txA.r.closed && !txA.r.close && txA.r.error == 0);
  CHECK(dispatcher.stale == 1);
  CHECK(peer.hw.log.find("V6 HFI stale response session 56360001 header 56797 dropped closed-or-detached 1 stale 1") != std::string::npos);

  // Late packets keep being dropped stale while the owner is attached, and the same rule applies once it is detached;
  // after detach the reader's own single-session rule returns to its pump for a packet of its own closed session.
  peer.postLate(sidB);
  CHECK(txB.pump() == 0 && dispatcher.stale == 2);
  dispatcher.detach(txA);
  CHECK(!txA.routeResponse);
  peer.postLate(sidB);
  CHECK(txB.pump() == 0 && dispatcher.stale == 3);
  peer.postLate(sidA);
  CHECK(txA.pump() == kErrHfi && txA.r.error == kErrHfi && dispatcher.stale == 3);
  dispatcher.detach(txB);

  // A session-local error latches the core against new opens but is not the core's fault: the healthy retirements go.
  core.core.quarantine(kErrHfi);
  CHECK(core.core.quarantineReason == kErrHfi && core.core.coreFault == kOk);
  CHECK(core.core.retireArena(A.mem) == kOk && core.core.retireArena(B.mem) == kOk && core.hw.arenaFrees == 2);
  for (uint32_t off = 0; off < 2u * 717225984u; off += 4096) CHECK(vsmmu::walk(core.core.tables, kArenaBase + off) == 0);
  CHECK(core.ucIntact());

  // The registry close semantics: B's unrecoverable lease is Poisoned (which quarantines every open), A's healthy close
  // returns its lease to Idle; the quarantine refuses -45 with the caller's word untouched, however often tried.
  CHECK(slots.closing(sidB, false) == 0);
  slots.closed(slotB, false, kErrHfi);
  CHECK(slots.lease[slotB].phase == Phase::Poisoned);
  CHECK(slots.closing(sidA, false) == 0);
  slots.closed(slotA, false);
  CHECK(slots.lease[slotA].phase == Phase::Idle && !slots.ownerOf(sidA) && slots.ownerOf(sidB) == nullptr);
  CHECK(slots.quarantined() && slots.sessionLimit() == 0);
  const uint32_t serial = slots.serial;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    uint32_t reopened = 0x12345678u;
    CHECK(slots.acquire(&reopened, &phase) == -45 && phase == 0 && reopened == 0x12345678u);
  }
  CHECK(slots.serial == serial && slots.live() == 1);
  CHECK(unsigned(slots.lease[slotA].phase) == 0);   // slot_phase as machdep.piano_video_vt_state reads it: Idle is 0
}
// ---------------------------------------------------------------------------- a session refusal ends that session alone (R1)
// pad1 Safari 2026-12-08: one session's first SETTINGS_CHANGE refused (there VP9 asked 11 pairs over 9) quarantined the core.
// Now: B's refused PSC is a session refusal; its fence close answers STOP/CLOSE, its arena retires, its lease goes Idle, the core
// is not latched, a fresh id acquires, and A keeps decoding on the same core.
static void sessionRefusalTests()
{
  Core core;
  Session A(3840, 2176, true, 10), B(3840, 2176, true, 10);
  CHECK(core.core.prepareResidentSession(A.mem) == kOk && core.core.prepareResidentSession(B.mem) == kOk);
  Slots slots;
  unsigned phase = 0;
  uint32_t sidA = 0, sidB = 0;
  CHECK(slots.acquire(&sidA, &phase) == 0 && slots.acquire(&sidB, &phase) == 0);
  const int slotA = slots.find(sidA), slotB = slots.find(sidB);
  slots.owner[slotA] = &A;
  slots.owner[slotB] = &B;
  DualPeer peer(core.core.mem, core.core.plan);
  peer.bind(peer.a, sidA, A.mem);
  peer.bind(peer.b, sidB, B.mem);
  peer.b.firmwareMinimum = 99;   // more pairs than B's layout holds: the first PSC is refused
  SelfTest<DualPeer> txA(peer, A.mem.layout), txB(peer, B.mem.layout);
  configure4K(txA, sidA, A);
  configure4K(txB, sidB, B);
  CHECK(slots.lease[slotA].start(sidA) && slots.lease[slotB].start(sidB));
  ResponseDispatcher<DualPeer> dispatcher;
  unsigned wakes = 0;
  dispatcher.wake = [](void *c) { ++*static_cast<unsigned *>(c); };
  dispatcher.wakeContext = &wakes;
  CHECK(dispatcher.attach(slotA, txA) && dispatcher.attach(slotB, txB));
  CHECK(txA.prepareInput() == 0 && txB.prepareInput() == 0);
  CHECK(txA.pump() == 0 && txB.pump() == 0);
  peer.hw.clock += 10000000;
  CHECK(txA.pump() == 0 && txB.pump() == 0);
  CHECK(txA.nativeInput(sidA, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(txB.nativeInput(sidB, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(txA.transaction() == 0);
  CHECK(txB.transaction() == kErrHfi && txB.r.errorType == 0x0100000cu && txB.sessionRefusal() && !txB.r.decoded);
  CHECK(txA.pump() == 0 && txA.r.error == 0);
  // The kernel's close chain for B (piano_video_native_close): a session refusal on a healthy core takes the fence close.
  CHECK(!core.core.watchdogSeen && !core.core.rep.fsr && !core.core.rep.error && core.core.coreFault == kOk);
  CHECK(slots.closing(sidB, false) == 0);
  const int rc = txB.closeRejectedStage();
  CHECK(rc == 0 && txB.r.closed && peer.b.closes == 1 && txB.r.error == kErrHfi);
  dispatcher.detach(txB);
  CHECK(core.core.retireArena(B.mem) == kOk);
  slots.closed(slotB, rc != 0, rc);
  CHECK(slots.lease[slotB].phase == Phase::Idle && !slots.quarantined() && slots.sessionLimit() == 16 && slots.live() == 1);
  CHECK(!core.core.quarantineReason && core.core.coreFault == kOk);
  uint32_t sidC = 0;
  CHECK(slots.acquire(&sidC, &phase) == 0 && sidC != sidB && sidC != sidA);   // a fresh id on the same boot
  // A decodes on: its first picture out, a second AU through.
  SelfTest<DualPeer>::OutputFrame out;
  CHECK(txA.popOutput(out) && out.token == kTimestamp && txA.releaseOutput(out.index, out.token) == 0);
  CHECK(txA.streamSubmit(kAccessUnit, sizeof kAccessUnit, kTimestamp + 1000000) == 0 && txA.pump() == 0);
  CHECK(txA.r.decoded == 2 && txA.r.error == 0);
  CHECK(txA.popOutput(out) && txA.releaseOutput(out.index, out.token) == 0);
  CHECK(txA.shutdown() == 0 && txA.r.closed);
  dispatcher.detach(txA);
}
// REA-av1-start-refused B on the shared core: B's START is answered with SESSION_ERROR (flags 4, payload 0). It is B's
// refusal alone: the close chain takes the fence branch, the lease returns to Idle, the core stays ready, a fresh session id
// follows, and A decodes on. The same START answered with SYSTEM_ERROR fails B with kErrSysError, which is not a refusal.
static void startRefusalTests()
{
  for (const uint32_t flags : {kHfiFwSessionError, kHfiFwSystemError}) {
    Core core;
    Session A(3840, 2176, true, 10), B(3840, 2176, true, 10);
    CHECK(core.core.prepareResidentSession(A.mem) == kOk && core.core.prepareResidentSession(B.mem) == kOk);
    Slots slots;
    unsigned phase = 0;
    uint32_t sidA = 0, sidB = 0;
    CHECK(slots.acquire(&sidA, &phase) == 0 && slots.acquire(&sidB, &phase) == 0);
    const int slotA = slots.find(sidA), slotB = slots.find(sidB);
    slots.owner[slotA] = &A;
    slots.owner[slotB] = &B;
    DualPeer peer(core.core.mem, core.core.plan);
    peer.bind(peer.a, sidA, A.mem);
    peer.bind(peer.b, sidB, B.mem);
    peer.b.startRefusal = flags;
    SelfTest<DualPeer> txA(peer, A.mem.layout), txB(peer, B.mem.layout);
    configure4K(txA, sidA, A);
    configure4K(txB, sidB, B);
    CHECK(slots.lease[slotA].start(sidA) && slots.lease[slotB].start(sidB));
    ResponseDispatcher<DualPeer> dispatcher;
    unsigned wakes = 0;
    dispatcher.wake = [](void *c) { ++*static_cast<unsigned *>(c); };
    dispatcher.wakeContext = &wakes;
    CHECK(dispatcher.attach(slotA, txA) && dispatcher.attach(slotB, txB));
    CHECK(txA.prepareInput() == 0);
    const int rcB = txB.prepareInput();
    const int pumpA = txA.pump();
    CHECK(pumpA == (flags == kHfiFwSystemError ? kErrSysError : 0) && txA.r.error == 0);
    if (flags == kHfiFwSystemError) {
      CHECK(rcB == kErrSysError && txB.r.error == kErrSysError && !txB.sessionRefusal() && txB.closeRejectedStage() == kErrArgument);
      continue;   // a core failure: the quarantine path of systemErrorTests
    }
    CHECK(rcB == kErrHfi && txB.r.errorType == 0x01000005u && txB.r.errorFlags == kHfiFwSessionError && txB.sessionRefusal());
    CHECK(!core.core.watchdogSeen && !core.core.rep.fsr && !core.core.rep.error && core.core.coreFault == kOk);
    CHECK(slots.closing(sidB, false) == 0);
    const int rc = txB.closeRejectedStage();
    CHECK(rc == 0 && txB.r.closed && peer.b.closes == 1 && txB.r.error == kErrHfi);
    dispatcher.detach(txB);
    CHECK(core.core.retireArena(B.mem) == kOk);
    slots.closed(slotB, rc != 0, rc);
    CHECK(slots.lease[slotB].phase == Phase::Idle && !slots.quarantined() && slots.live() == 1);
    CHECK(!core.core.quarantineReason && core.core.coreFault == kOk);
    uint32_t sidC = 0;
    CHECK(slots.acquire(&sidC, &phase) == 0 && sidC != sidB && sidC != sidA);
    // A decodes on: its first picture goes through the ordinary open/start/PSC path.
    CHECK(txA.nativeInput(sidA, kAccessUnit, sizeof kAccessUnit, kTimestamp));
    CHECK(txA.transaction() == 0 && txA.pump() == 0 && txA.r.decoded == 1 && txA.r.error == 0);
    CHECK(txA.shutdown(true) == 0 && txA.r.closed);
    dispatcher.detach(txA);
  }
}
// SOL-review-video-av1-quarantine-1222 P1 on the shared core: B's property write is refused by a payload-less echo flagged
// SESSION_ERROR (no 0x0400000x packet). The protocol's error scope, not an id list: here B's DEC_START_FROM_RAP and
// HOST_MAX writes (any property behaves the same; the AV1 DRAP/OP_POINT cases are in session_host). It is B's refusal alone:
// the fence close sends CLOSE only (START never went out), B's arena retires, the lease is Idle, the core is not latched,
// a fresh id acquires, and A, live on the same core, decodes its first picture.
static void propertyRefusalTests()
{
  const std::vector<uint32_t> refusals[] = {{0x03000169}, {0x03000169, 0x03000123}};
  for (const std::vector<uint32_t> &refuse : refusals) {
    Core core;
    Session A(3840, 2176, true, 10), B(3840, 2176, true, 10);
    CHECK(core.core.prepareResidentSession(A.mem) == kOk && core.core.prepareResidentSession(B.mem) == kOk);
    Slots slots;
    unsigned phase = 0;
    uint32_t sidA = 0, sidB = 0;
    CHECK(slots.acquire(&sidA, &phase) == 0 && slots.acquire(&sidB, &phase) == 0);
    const int slotA = slots.find(sidA), slotB = slots.find(sidB);
    slots.owner[slotA] = &A;
    slots.owner[slotB] = &B;
    DualPeer peer(core.core.mem, core.core.plan);
    peer.bind(peer.a, sidA, A.mem);
    peer.bind(peer.b, sidB, B.mem);
    peer.b.refuseProperties = refuse;
    SelfTest<DualPeer> txA(peer, A.mem.layout), txB(peer, B.mem.layout);
    configure4K(txA, sidA, A);
    configure4K(txB, sidB, B);
    CHECK(slots.lease[slotA].start(sidA) && slots.lease[slotB].start(sidB));
    ResponseDispatcher<DualPeer> dispatcher;
    unsigned wakes = 0;
    dispatcher.wake = [](void *c) { ++*static_cast<unsigned *>(c); };
    dispatcher.wakeContext = &wakes;
    CHECK(dispatcher.attach(slotA, txA) && dispatcher.attach(slotB, txB));
    CHECK(txA.prepareInput() == 0);
    const int rcB = txB.prepareInput();
    CHECK(txA.pump() == 0 && txA.r.error == 0);   // A untouched
    CHECK(rcB == kErrHfi && txB.r.errorType == refuse[0] && txB.r.errorFlags == kHfiFwSessionError && txB.r.errorPort == 1);
    CHECK(txB.sessionRefusal() && !txB.inputStarted && !peer.b.input);
    CHECK(!core.core.watchdogSeen && !core.core.rep.fsr && !core.core.rep.error && core.core.coreFault == kOk);
    CHECK(slots.closing(sidB, false) == 0);
    const int rc = txB.closeRejectedStage();
    CHECK(rc == 0 && txB.r.closed && peer.b.stops == 0 && peer.b.closes == 1 && txB.r.errorType == refuse[0]);
    dispatcher.detach(txB);
    CHECK(core.core.retireArena(B.mem) == kOk);
    slots.closed(slotB, rc != 0, rc);
    CHECK(slots.lease[slotB].phase == Phase::Idle && !slots.quarantined() && slots.sessionLimit() > 0 && slots.live() == 1);
    CHECK(!core.core.quarantineReason && core.core.coreFault == kOk);
    uint32_t sidC = 0;
    CHECK(slots.acquire(&sidC, &phase) == 0 && sidC != sidB && sidC != sidA);
    CHECK(txA.nativeInput(sidA, kAccessUnit, sizeof kAccessUnit, kTimestamp));
    CHECK(txA.transaction() == 0 && txA.pump() == 0 && txA.r.decoded == 1 && txA.r.error == 0);
    CHECK(txA.shutdown(true) == 0 && txA.r.closed);
    dispatcher.detach(txA);
  }
}
// REA-vp9-two-session-buffer on the shared core: A's BUFFER answer breaks its registration (the echoed iova is not the
// registered one: the firmware's refusal of that buffer, header 21733 on the pad2 capture). It is A's refusal alone: the close
// chain takes the fence branch, A's slot and arena go back, the lease is Idle, the core is not latched (sessionLimit() > 0),
// a fresh id acquires, and B decodes its first frame on the same core with no -45. SYSTEM_ERROR / unanswered CLOSE paths are
// pinned by systemErrorTests and the stream_host truth table.
static void bufferRefusalTests()
{
  Core core;
  Session A(3840, 2176, true, 10), B(3840, 2176, true, 10);
  CHECK(core.core.prepareResidentSession(A.mem) == kOk && core.core.prepareResidentSession(B.mem) == kOk);
  Slots slots;
  unsigned phase = 0;
  uint32_t sidA = 0, sidB = 0;
  CHECK(slots.acquire(&sidA, &phase) == 0 && slots.acquire(&sidB, &phase) == 0);
  const int slotA = slots.find(sidA), slotB = slots.find(sidB);
  slots.owner[slotA] = &A;
  slots.owner[slotB] = &B;
  DualPeer peer(core.core.mem, core.core.plan);
  peer.bind(peer.a, sidA, A.mem);
  peer.bind(peer.b, sidB, B.mem);
  peer.a.fbdIovaSkew = 4096;
  SelfTest<DualPeer> txA(peer, A.mem.layout), txB(peer, B.mem.layout);
  configure4K(txA, sidA, A);
  configure4K(txB, sidB, B);
  CHECK(slots.lease[slotA].start(sidA) && slots.lease[slotB].start(sidB));
  ResponseDispatcher<DualPeer> dispatcher;
  unsigned wakes = 0;
  dispatcher.wake = [](void *c) { ++*static_cast<unsigned *>(c); };
  dispatcher.wakeContext = &wakes;
  CHECK(dispatcher.attach(slotA, txA) && dispatcher.attach(slotB, txB));
  CHECK(txA.prepareInput() == 0 && txB.prepareInput() == 0);
  CHECK(txA.pump() == 0 && txB.pump() == 0);
  peer.hw.clock += 10000000;
  CHECK(txA.pump() == 0 && txB.pump() == 0);
  CHECK(txA.nativeInput(sidA, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(txB.nativeInput(sidB, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  // A's transaction ends with its picture still queued in the firmware's answer; the refusal lands when A reads it.
  CHECK(txA.transaction() == 0);
  CHECK(txA.pump() == kErrHfi && txA.r.error == kErrHfi && txA.r.errorType == 0x01000009u && txA.sessionRefusal());
  CHECK(txB.transaction() == 0 && txB.r.error == 0);   // B is untouched
  CHECK(!core.core.watchdogSeen && !core.core.rep.fsr && !core.core.rep.error && core.core.coreFault == kOk);
  CHECK(core.core.arenasLive() == 2);
  CHECK(slots.closing(sidA, false) == 0);
  const int rc = txA.closeRejectedStage();
  CHECK(rc == 0 && txA.r.closed && peer.a.stops != 0 && peer.a.closes == 1 && txA.r.error == kErrHfi);
  dispatcher.detach(txA);
  const uint32_t baseA = A.mem.layout.base;
  const unsigned pagesA = A.mem.arena.arenaBytes / 4096;
  CHECK(core.core.retireArena(A.mem) == kOk && core.hw.arenaFrees == 1 && core.core.arenasLive() == 1);
  for (unsigned i = 0; i < pagesA; ++i) CHECK(vsmmu::walk(core.core.tables, baseA + 4096 * i) == 0);   // A's pages are back
  slots.closed(slotA, rc != 0, rc);
  CHECK(slots.lease[slotA].phase == Phase::Idle && !slots.ownerOf(sidA) && !slots.quarantined() && slots.sessionLimit() > 0 &&
        slots.live() == 1);
  CHECK(!core.core.quarantineReason && core.core.coreFault == kOk);
  uint32_t sidC = 0;
  CHECK(slots.acquire(&sidC, &phase) == 0 && sidC != sidA && sidC != sidB);   // a fresh id on the same boot: no -45
  // B decodes: its first picture out, released, a second AU through.
  SelfTest<DualPeer>::OutputFrame out;
  CHECK(txB.pump() == 0 && txB.popOutput(out) && out.token == kTimestamp && txB.releaseOutput(out.index, out.token) == 0);
  CHECK(txB.streamSubmit(kAccessUnit, sizeof kAccessUnit, kTimestamp + 1000000) == 0 && txB.pump() == 0);
  CHECK(txB.r.decoded == 2 && txB.r.error == 0);
  CHECK(txB.popOutput(out) && txB.releaseOutput(out.index, out.token) == 0);
  CHECK(txB.shutdown() == 0 && txB.r.closed);
  dispatcher.detach(txB);
}
// ---------------------------------------------------------------------------- firmware system error: the core still quarantines
// A core-global failure routed through the dispatcher is returned to the reader as well: every live session fails, the
// fail-closed cleanup of the owner that recorded it aborts, a healthy sibling still confirms STOP/CLOSE, the core's fault
// is latched, every arena stays held (released by nothing), and both leases go Poisoned so every later open is -45.
static void systemErrorTests()
{
  Core core;
  Session A(3840, 2176, true, 10), B(3840, 2176, true, 10);
  CHECK(core.core.prepareResidentSession(A.mem) == kOk && core.core.prepareResidentSession(B.mem) == kOk);
  Slots slots;
  unsigned phase = 0;
  uint32_t sidA = 0, sidB = 0;
  CHECK(slots.acquire(&sidA, &phase) == 0 && slots.acquire(&sidB, &phase) == 0);
  const int slotA = slots.find(sidA), slotB = slots.find(sidB);
  slots.owner[slotA] = &A;
  slots.owner[slotB] = &B;
  DualPeer peer(core.core.mem, core.core.plan);
  peer.bind(peer.a, sidA, A.mem);
  peer.bind(peer.b, sidB, B.mem);
  SelfTest<DualPeer> txA(peer, A.mem.layout), txB(peer, B.mem.layout);
  configure4K(txA, sidA, A);
  configure4K(txB, sidB, B);
  CHECK(slots.lease[slotA].start(sidA) && slots.lease[slotB].start(sidB));
  ResponseDispatcher<DualPeer> dispatcher;
  unsigned wakes = 0;
  dispatcher.wake = [](void *c) { ++*static_cast<unsigned *>(c); };
  dispatcher.wakeContext = &wakes;
  CHECK(dispatcher.attach(slotA, txA) && dispatcher.attach(slotB, txB));
  CHECK(txA.prepareInput() == 0 && txB.prepareInput() == 0 && txA.pump() == 0 && txB.pump() == 0);
  CHECK(txA.nativeInput(sidA, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(txB.nativeInput(sidB, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(txA.transaction() == 0 && txB.transaction() == 0 && txA.pump() == 0 && txB.pump() == 0);
  CHECK(txA.r.decoded == 1 && txB.r.decoded == 1 && txA.ledger.pending == 1 && txB.ledger.pending == 1);

  // A firmware system error wearing a session's header: the dispatcher routes it, its receive fails the owning session
  // with kErrSysError and the reader gets the same code back (the core path is kept, as with one session).
  peer.reply({DualPeer::packet(0x05000001, kHfiFwSystemError, 0, 0)}, sidB);
  CHECK(txA.pump() == kErrSysError);
  CHECK(txA.r.error == 0);   // the reader's own session did not fail; the system error is its rc, not its error
  CHECK(txB.r.error == kErrSysError && txB.routedError && txB.r.errorType == 0x05000001 &&
        txB.r.errorFlags == kHfiFwSystemError && txB.r.errorPort == 0);
  CHECK(wakes == 3);

  // The kernel's close pass on both: the ledger is cancelled, then the fail-closed cleanup.
  txA.ledger.cancel();
  txB.ledger.cancel();
  CHECK(txA.shutdown(true) == kErrSysError);
  CHECK(peer.a.stops == 0 && peer.a.closes == 0 && !txA.r.closed && txA.r.close == kErrSysError);
  CHECK(txB.shutdown(true) == kErrSysError);   // the owner of the system error aborts its cleanup at the first error
  CHECK(peer.b.stops == 0 && peer.b.closes == 0 && txB.r.close == kErrSysError && txB.r.error == kErrSysError);
  CHECK(!txB.r.closed);

  // The quarantine: the latch and the core's fault, every arena held (released by nothing), both leases Poisoned.
  CHECK(peer.coreFault == kErrSysError);
  core.core.quarantine(peer.coreFault);
  CHECK(core.core.quarantineReason == kErrSysError && core.core.coreFault == kErrSysError);
  CHECK(core.core.retireArena(A.mem) == kErrSmmu && core.core.retireArena(B.mem) == kErrSmmu);
  CHECK(core.hw.arenaFrees == 0 && core.core.arenasLive() == 2);   // held: every live entry stays under a possible DMA
  CHECK(A.mem.arena.arena && B.mem.arena.arena && core.translated(A.mem) && core.translated(B.mem) && core.ucIntact());
  // The registry close, as piano_video_native_close ends it (closed(slot, rc && held, rc)): the core error is not
  // recoverable, so both leases go Poisoned with their arenas retained.
  CHECK(slots.closing(sidA, false) == 0);
  slots.closed(slotA, true, kErrSysError);
  CHECK(slots.closing(sidB, false) == 0);
  slots.closed(slotB, true, kErrSysError);   // its cleanup aborted with its arena held
  CHECK(slots.lease[slotA].phase == Phase::Poisoned && slots.lease[slotB].phase == Phase::Poisoned);
  CHECK(slots.quarantined() && slots.sessionLimit() == 0 && slots.live() == 2);
  const uint32_t serial = slots.serial;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    uint32_t reopened = 0x12345678u;
    CHECK(slots.acquire(&reopened, &phase) == -45 && phase == 0 && reopened == 0x12345678u);
  }
  CHECK(slots.serial == serial);
}
static void mixedTransactions()
{
  for (const bool hevc : {false, true}) {
    Core core;
    Session A(3840, 2176, true, 10);
    SessionMemory B;
    Slots slots;
    unsigned phase = 0;
    uint32_t sidA = 0, sidB = 0;
    CHECK(slots.acquire(&sidA, &phase) == 0 && slots.acquire(&sidB, &phase, stream::Kind::Encode) == 0);
    const int slotA = slots.find(sidA), slotB = slots.find(sidB, stream::Kind::Encode);
    DualPeer peer(core.core.mem, core.core.plan);
    SelfTest<DualPeer> decode(peer, A.mem.layout);
    enc::EncodeSelfTest<DualPeer> encode(peer, B.layout);
    configure4K(decode, sidA, A);
    encode.streaming = true;
    encode.sessionId = sidB;
    encode.backing = &B.arena;
    if (hevc) {
      encode.set.codec = enc::CodecEncodeHevc;
      encode.set.profile = enc::HevcMain;
      encode.set.level = enc::LevelHevc50;
    }
    CHECK(encode.g.configure(640, 480, encode.set.codec));
    B.encoding = &encode.g;
    CHECK(core.core.prepareResidentSession(A.mem) == 0 && core.core.prepareResidentSession(B) == 0);
    CHECK(B.layout.base >= A.mem.layout.base + A.mem.layout.arenaBytes());
    CHECK(core.translated(A.mem) && core.translated(B) && core.core.arenasLive() == 2);
    peer.bind(peer.a, sidA, A.mem);
    peer.bind(peer.b, sidB, B);
    peer.b.encoding = true;
    ResponseDispatcher<DualPeer> dispatcher;
    CHECK(dispatcher.attach(slotA, decode) && dispatcher.attach(slotB, encode));
    CHECK(decode.prepareInput() == 0 && slots.lease[slotA].start(sidA));
    CHECK(encode.startSession() == 0 && slots.lease[slotB].start(sidB));
    CHECK(decode.nativeInput(sidA, kAccessUnit, sizeof kAccessUnit, kTimestamp));
    CHECK(decode.transaction() == 0 && decode.pump() == 0);
    SelfTest<DualPeer>::OutputFrame picture;
    CHECK(decode.popOutput(picture) && picture.token == kTimestamp);
    CHECK(decode.releaseOutput(picture.index, picture.token) == 0);

    const std::vector<uint8_t> raw(encode.g.rawBytes, 0x70);
    for (unsigned n = 1; n <= 2; ++n) {
      const uint64_t token = kTimestamp + n, timestamp = uint64_t(n) * 33'333'333;
      CHECK(encode.submitStream(raw.data(), raw.size(), timestamp) == 0);
      CHECK(decode.streamSubmit(kAccessUnit, sizeof kAccessUnit, token) == 0);
      // Either worker can consume the other's EBD/FBD packets.
      CHECK((n == 1 ? decode.pump() : encode.pump()) == 0);
      CHECK(decode.popOutput(picture) && picture.token == token && decode.releaseOutput(picture.index, token) == 0);
      uint8_t sample[16] = {};
      uint32_t bytes = 0;
      uint64_t got = 0;
      CHECK(encode.takeStream(sample, sizeof sample, bytes, got) == 0 && bytes == 6 && got == timestamp && sample[4] == 0x65);
    }
    CHECK(encode.r.etb == 2 && encode.r.ebd == 2 && encode.r.fbd == 2 && decode.r.decoded == 3);

    // The decoder reads an encoder-local error. The encoder still fences DMA and releases just its arena.
    peer.reply({DualPeer::packet(0x04000001, kHfiFwSessionError, 0, 0)}, sidB);
    CHECK(decode.pump() == 0 && !decode.r.error && encode.pump() == kErrHfi && !peer.coreFault);
    CHECK(!slots.lease[slotB].closing(sidB, false) && encode.shutdown() == 0 && encode.r.closed);
    dispatcher.detach(encode);
    const uint32_t encoderBase = B.layout.base;
    CHECK(core.core.retireArena(B) == 0);
    slots.closed(slotB, false);
    CHECK(!slots.quarantined() && slots.live() == 1 && !vsmmu::walk(core.core.tables, encoderBase));
    CHECK(core.translated(A.mem) && core.core.arenasLive() == 1 && peer.b.stops == 2 && peer.b.closes == 1);
    peer.reply({DualPeer::packet(enc::PropPictureType, 0, enc::PortBitstream, 1, {enc::PictureIdr})}, sidB);
    CHECK(decode.streamSubmit(kAccessUnit, sizeof kAccessUnit, kTimestamp + 3) == 0 && decode.pump() == 0);
    CHECK(dispatcher.stale == 1 && decode.r.decoded == 4 && decode.popOutput(picture) &&
          picture.token == kTimestamp + 3 && decode.releaseOutput(picture.index, picture.token) == 0);
    CHECK(decode.shutdown() == 0 && core.core.retireArena(A.mem) == 0 && core.ucIntact());
    dispatcher.detach(decode);
  }
  if (!failures) std::puts("Mixed native HFI PASS: AVC/HEVC output interleaved with Main10 decode, both readers route, encoder error and CLOSE preserve decode");
}

// -------------------------------------------------------------------------- the load admission the kernel's prepare sums
// codec::sessionMbpf/sessionMbps are the exact helpers PianoVideo.cpp's native_prepare sums over the live owners (the
// iris_get_mbpf style check): the refusal is `mbpf > kCoreMbpf || mbps > kCoreMbps`, so a sum landing exactly on a
// budget passes. An unknown stream rate counts as DEFAULT_FPS, as Linux does.
static codec::Config hevc4k(uint32_t scale)   // the fixed clock (scale/units) of a 4K30 or 4K60 stream
{
  codec::Config c{};
  c.hevcMode = true;
  c.depth = 10;
  c.s.width = 3840;
  c.s.height = 2160;
  c.s.codedWidth = 3840;
  c.s.codedHeight = 2176;
  c.hevc.s.width = 3840;
  c.hevc.s.height = 2160;
  c.hevc.s.codedWidth = 3840;
  c.hevc.s.codedHeight = 2176;
  c.hevc.s.timing = hevc::Timing{1000u, scale, 1u, 1u};
  return c;
}
static void loadSums(const std::vector<codec::Config> &live, uint64_t *mbpf, uint64_t *mbps)
{
  *mbpf = *mbps = 0;
  for (const auto &c : live) { *mbpf += codec::sessionMbpf(c); *mbps += codec::sessionMbps(c); }
}
static bool loadAdmits(const std::vector<codec::Config> &live)
{
  uint64_t mbpf = 0, mbps = 0;
  loadSums(live, &mbpf, &mbps);
  return !(mbpf > codec::kCoreMbpf || mbps > codec::kCoreMbps);   // the kernel's refusal test, negated
}
static void mixedAdmission()
{
  const auto d30 = hevc4k(30000);
  codec::Workload load;
  for (unsigned n = 0; n < 7; ++n) load.add({codec::sessionMbpf(d30), codec::sessionMbps(d30)});
  const auto avc = codec::encoderWorkload(3840, 2160, 0);
  auto exact = load;
  exact.add(avc);
  CHECK(avc.mbpf == 32400 && avc.mbps == 972000 && exact.mbps == codec::kCoreMbps && exact.fits());
  auto tooFast = load;
  tooFast.add(codec::encoderWorkload(3840, 2160, 31));
  CHECK(tooFast.mbpf <= codec::kCoreMbpf && tooFast.mbps > codec::kCoreMbps && !tooFast.fits());
  codec::Workload tooWide;
  const auto d1 = hevc4k(1000);
  for (unsigned n = 0; n < 8; ++n) tooWide.add({codec::sessionMbpf(d1), codec::sessionMbps(d1)});
  const auto hevc = codec::encoderWorkload(3840, 2176, 60);
  tooWide.add(hevc);
  CHECK(hevc.mbpf == 32640 && hevc.mbps == 1958400 && tooWide.mbps < codec::kCoreMbps && !tooWide.fits());

  // A single-bank core where two 4K Main10 layouts leave enough MBPS but no contiguous IOVA for a 4K encoder.
  ArenaIova arena;
  arena.tables(vsmmu::kMaxSessionTablePages - 1);
  Layout decA, decB, encoder;
  enc::Geometry geometry;
  CHECK(decA.initHevc(3840, 2176, 10) && decB.initHevc(3840, 2176, 10) && geometry.configure(3840, 2160));
  CHECK(enc::buildLayout(encoder, geometry));
  CHECK(arena.placeLayout(decA) && arena.placeLayout(decB));
  CHECK(!arena.placeLayout(encoder));
  CHECK(arena.releaseLayout(decA) && arena.placeLayout(encoder));
  CHECK(arena.releaseLayout(encoder) && arena.releaseLayout(decB));
  if (!failures) std::puts("Mixed native admission PASS: shared MBPF and MBPS bounds, default encoder rate, IOVA reuse after one close");
}

static void loadRefusalTests()
{
  CHECK(codec::kCoreMbpf == 278528u && codec::kCoreMbps == 7776000u && codec::kDefaultFps == 30u);
  const codec::Config c30 = hevc4k(30000), c60 = hevc4k(60000);
  CHECK(codec::sessionMbpf(c30) == 32400ull && codec::sessionMbpf(c60) == 32400ull);   // the SPS picture 3840x2160, not the CTB-aligned 2176
  CHECK(codec::sessionMbps(c30) == 972000ull && codec::sessionMbps(c60) == 1944000ull);
  codec::Config unknown = c30;
  unknown.hevc.s.timing = hevc::Timing{};   // a stream with no fixed clock
  CHECK(codec::admittedRate(unknown).den == 0);
  CHECK(codec::sessionMbps(unknown) == 32400ull * codec::kDefaultFps);   // DEFAULT_FPS, as Linux does
  // Eight 4K30 sessions land exactly on both budgets and pass; the ninth is refused by MBPF alone (the sums below).
  unsigned refusedLoad = 0;
  auto admit = [&](std::vector<codec::Config> &live, const codec::Config &c) {
    uint64_t mbpf = 0, mbps = 0;
    loadSums(live, &mbpf, &mbps);
    mbpf += codec::sessionMbpf(c);
    mbps += codec::sessionMbps(c);
    if (mbpf > codec::kCoreMbpf || mbps > codec::kCoreMbps) { ++refusedLoad; return false; }   // the kernel's V9c cycle refused reason load
    live.push_back(c);
    return true;
  };
  std::vector<codec::Config> live;
  for (unsigned n = 0; n < 8; ++n) CHECK(admit(live, c30));
  uint64_t mbpf = 0, mbps = 0;
  loadSums(live, &mbpf, &mbps);
  CHECK(mbpf == 259200ull && mbps == 7776000ull && loadAdmits(live));   // exactly on the MBPS budget: passes (<=)
  CHECK(!admit(live, c30));
  loadSums(live, &mbpf, &mbps);
  CHECK(mbpf == 259200ull && mbps == 7776000ull);   // the refusal changed nothing
  // The ninth 4K30: MBPF 291600 crosses the bound (the check's first condition, the one that fires) and the MBPS sum
  // passes it too; the refusal opens nothing and the eight keep their exact sums.
  CHECK(mbpf + codec::sessionMbpf(c30) > codec::kCoreMbpf && mbps + codec::sessionMbps(c30) > codec::kCoreMbps);
  // Four 4K60 land exactly on the MBPS budget; the fifth fits MBPF alone (162000) and is refused by MBPS alone.
  live.clear();
  for (unsigned n = 0; n < 4; ++n) CHECK(admit(live, c60));
  loadSums(live, &mbpf, &mbps);
  CHECK(mbpf == 129600ull && mbps == 7776000ull && loadAdmits(live));
  CHECK(!admit(live, c60));
  CHECK(5ull * codec::sessionMbpf(c60) == 162000ull && 5ull * codec::sessionMbps(c60) > codec::kCoreMbps);   // MBPS-only refusal
  CHECK(refusedLoad == 2);   // refused-load in machdep.piano_video_vt_state: the 9th 4K30 and the 5th 4K60
  // A mixed load that fits: one 4K60 with four 4K30, well inside both budgets.
  live.clear();
  live.push_back(c60);
  for (unsigned n = 0; n < 4; ++n) CHECK(admit(live, c30));
  loadSums(live, &mbpf, &mbps);
  CHECK(mbpf == 162000ull && mbps == 5832000ull && loadAdmits(live) && refusedLoad == 2);
}
// ------------------------------------------------------------------------- the measured rate is a clock vote, not a share
// pad1 2026-12-13 22:14 (aerial switch): two 3840x2160 240 fps Main10 aerials without a fixed clock (coded-rate 0/0). The
// live one measured 7775144 MB/s of sample time and the kernel had made that its admission share, so the next aerial's
// prepare summed 8747144/7776000 ("V9c cycle refused reason load", lease-pending, 1136 first-picture-not-IDR) and a window
// with both live killed one mid-stream (stage 70 -16, 15078 refused dfrm). codec::LiveRate is what PianoVideo.cpp's
// NativeOwner holds: liveWorkload sums share(), streamLoad votes clock().
static void liveRateTests()
{
  codec::Config aerial = hevc4k(30000);
  aerial.hevc.s.timing = hevc::Timing{};   // the aerial's SPS/VPS carry no fixed clock
  const uint32_t admitted = uint32_t(codec::sessionMbps(aerial));
  CHECK(admitted == 972000u && codec::sessionMbpf(aerial) == 32400u);
  constexpr uint32_t measured240 = 7775144;   // the live session's window in the 22:14:16 refusal (8747144 - 972000)
  codec::LiveRate a;
  a.admitted = admitted;
  CHECK(a.clock() == admitted && a.share() == admitted);
  CHECK(a.measure(measured240, 0) && !a.measure(measured240, 0));   // a second identical window moves no vote
  CHECK(a.clock() == measured240);    // DVFS still sees the 240 fps preroll
  CHECK(a.share() == admitted);       // the admission share stays the admitted rate
  // The next aerial's prepare (admitWorkload: the live shares plus the new session's sessionMbps) is admitted.
  codec::Workload next;
  next.add({codec::sessionMbpf(aerial), a.share()});
  next.add({codec::sessionMbpf(aerial), admitted});
  CHECK(next.fits() && next.mbps == 1944000u && next.mbpf == 64800u);
  // Both live and both measuring 240 fps windows: the shares still fit, and the summed clock vote is above the core's
  // rate, which oppForLoad turns into the top OPP. Nothing in a window refuses.
  codec::LiveRate b;
  b.admitted = admitted;
  CHECK(b.measure(measured240, 0));
  codec::Workload both;
  both.add({codec::sessionMbpf(aerial), a.share()});
  both.add({codec::sessionMbpf(aerial), b.share()});
  CHECK(both.fits() && uint64_t(a.clock()) + b.clock() > codec::kCoreMbps);
  // A fixed clock stays the floor of the vote and the share: a 4K60 stream measuring 30 fps still votes 1944000.
  const auto c60 = hevc4k(60000);
  codec::LiveRate fixed;
  fixed.admitted = uint32_t(codec::sessionMbps(c60));
  CHECK(fixed.measure(admitted, fixed.admitted) && fixed.clock() == 1944000u && fixed.share() == 1944000u);
  // The capacity bounds still refuse: the ninth 4K aerial crosses MBPF (the DPB/arena bound; loadRefusalTests: its
  // default-rate MBPS sum crosses too), and declared rates refuse by MBPS (loadRefusalTests: the fifth 4K60).
  codec::Workload nine;
  for (unsigned n = 0; n < 9; ++n) nine.add({codec::sessionMbpf(aerial), admitted});
  CHECK(nine.mbpf > codec::kCoreMbpf && !nine.fits());
  if (!failures) std::puts("Live rate PASS: a 240 fps aerial's measured demand moves the clock vote only; the next aerial is admitted beside it, the MBPF bound still refuses the ninth");
}
// ---------------------------------------------------------------------------------- IOVA and slot admission on a real core
// The aperture admits 8 AVC 1080p or 10 HEVC8 1080p or two 4K Main10 (the third refused with no MMIO write and no change
// to the two); the 16-slot bound refuses the 17th open with -16 while a shrunk layout proves the aperture could hold
// more; a failure poisons a lease and the effective limit reads 0.
static void admissionTests()
{
  unsigned refusedIova = 0;
  {
    Core core;
    Session A(3840, 2176, true, 10), B(3840, 2176, true, 10), C(3840, 2176, true, 10);
    CHECK(core.core.prepareResidentSession(A.mem) == kOk && A.mem.layout.arenaBytes() == 717225984u);
    CHECK(core.core.prepareResidentSession(B.mem) == kOk);
    const unsigned writesBefore = core.hw.writes;
    CHECK(core.core.prepareResidentSession(C.mem) == kErrNoMemory && core.core.sessionRefused);   // the aperture is full
    ++refusedIova;
    CHECK(core.hw.writes == writesBefore);   // refused before any hardware side effect: no alloc, no map, no TLB sync
    CHECK(core.hw.arenaAllocs == 2 && !C.mem.arena && core.core.arenasLive() == 2);
    CHECK(A.mem.layout.base == kArenaBase && B.mem.layout.base == A.mem.layout.base + A.mem.layout.arenaBytes());
    CHECK(core.translated(A.mem) && core.translated(B.mem) && core.ucIntact());
    CHECK(core.core.retireArena(A.mem) == kOk);   // the released range takes the third by first fit
    CHECK(core.core.prepareResidentSession(C.mem) == kOk && C.mem.layout.base == kArenaBase &&
          C.mem.arena.arena != B.mem.arena.arena && core.translated(C.mem) && core.translated(B.mem));
  }
  {
    // The AVC 1080p ladder: the aperture holds eight, and the ninth is refused by the IOVA with nothing written.
    Core core;
    std::vector<Session> sessions;
    sessions.reserve(9);
    for (unsigned n = 0; n < 8; ++n) {
      sessions.emplace_back(1920, 1088, false, 8);
      CHECK(core.core.prepareResidentSession(sessions.back().mem) == kOk);
      CHECK(sessions.back().mem.layout.arenaBytes() == 186646528u);
      CHECK(sessions.back().mem.layout.base == kArenaBase + n * 186646528u);
    }
    CHECK(core.hw.arenaAllocs == 8 && core.translated(sessions[7].mem) && core.ucIntact());
    const unsigned writesBefore = core.hw.writes;
    Session ninth(1920, 1088, false, 8);
    CHECK(core.core.prepareResidentSession(ninth.mem) == kErrNoMemory && core.core.sessionRefused);
    ++refusedIova;
    CHECK(core.hw.writes == writesBefore && core.hw.arenaAllocs == 8 && !ninth.mem.arena);
    CHECK(core.translated(sessions[7].mem) && core.ucIntact());   // the eight stay exactly as they were
  }
  {
    // The HEVC8 1080p ladder: the aperture holds ten, and the eleventh is refused the same way.
    Core core;
    std::vector<Session> sessions;
    sessions.reserve(11);
    for (unsigned n = 0; n < 10; ++n) {
      sessions.emplace_back(1920, 1088, true, 8);
      CHECK(core.core.prepareResidentSession(sessions.back().mem) == kOk);
      CHECK(sessions.back().mem.layout.arenaBytes() == 155189248u);
      CHECK(sessions.back().mem.layout.base == kArenaBase + n * 155189248u);
    }
    CHECK(core.hw.arenaAllocs == 10 && core.translated(sessions[9].mem) && core.ucIntact());
    const unsigned writesBefore = core.hw.writes;
    Session eleventh(1920, 1088, true, 8);
    CHECK(core.core.prepareResidentSession(eleventh.mem) == kErrNoMemory && core.core.sessionRefused);
    ++refusedIova;
    CHECK(core.hw.writes == writesBefore && core.hw.arenaAllocs == 10 && !eleventh.mem.arena);
    CHECK(core.translated(sessions[9].mem) && core.ucIntact());
  }
  {
    // The 16-slot bound with a shrunk layout (the test hook is the session's own selection): every id of the boot's
    // serial, the 17th open refused -16 naming a live lease's phase with the caller's word untouched.
    Slots slots;
    unsigned phase = 0;
    for (unsigned n = 0; n < 16; ++n) {
      uint32_t sid = 0;
      // The grant carries the new id in the caller's word; *phase names the first live lease (none for the first open).
      CHECK(slots.acquire(&sid, &phase) == 0 && sid == 0x56360001u + n && phase == (n ? unsigned(Phase::Running) : 0u));
      CHECK(slots.lease[n].phase == Phase::Reserved);
      CHECK(slots.find(sid) == int(n) && slots.lease[n].start(sid) && slots.sessionLimit() == 16);
    }
    CHECK(slots.live() == 16);
    uint32_t seventeenth = 0xdeadbeefu;
    CHECK(slots.acquire(&seventeenth, &phase) == -16 && phase == unsigned(Phase::Running) && seventeenth == 0xdeadbeefu);
    CHECK(slots.live() == 16 && slots.serial == 16);   // nothing touched: the bound refused, the serial did not advance
    // The aperture could hold more: the tiny 320x256 HEVC8 layout (35651584 bytes) fits sixteen on one core, and
    // seventeen fresh prepares on another prove the 17th refusal was the slot bound, not the IOVA.
    Core tiny;
    std::vector<Session> sessions;
    sessions.reserve(33);
    for (unsigned n = 0; n < 16; ++n) {
      sessions.emplace_back(320, 256, true, 8);
      CHECK(tiny.core.prepareResidentSession(sessions.back().mem) == kOk);
      CHECK(sessions.back().mem.layout.arenaBytes() == 35651584u);
      CHECK(sessions.back().mem.layout.base == kArenaBase + n * 35651584u);
    }
    CHECK(tiny.hw.arenaAllocs == 16 && tiny.translated(sessions[15].mem) && tiny.ucIntact());
    Core tiny2;
    for (unsigned n = 0; n < 17; ++n) {
      sessions.emplace_back(320, 256, true, 8);
      CHECK(tiny2.core.prepareResidentSession(sessions.back().mem) == kOk);   // the 17th fits the aperture
      CHECK(sessions.back().mem.layout.base == kArenaBase + n * 35651584u);
    }
    CHECK(tiny2.hw.arenaAllocs == 17 && tiny2.translated(sessions[32].mem) && tiny2.ucIntact());
    // A failed session poisons its lease: the effective limit reads 0 and every open is refused -45.
    CHECK(slots.closing(0x56360001u, false) == 0);
    slots.closed(0, true, -70);
    CHECK(slots.quarantined() && slots.sessionLimit() == 0);
    uint32_t reopened = 0x12345678u;
    CHECK(slots.acquire(&reopened, &phase) == -45 && phase == 0 && reopened == 0x12345678u);
    CHECK(slots.live() == 16 && slots.serial == 16);
  }
  CHECK(refusedIova == 3);   // refused-iova in machdep.piano_video_vt_state: the third 4K, the ninth AVC, the eleventh HEVC8
}

}  // namespace

int main()
{
  testram::bind();
  twoSessionTests();
  sessionRefusalTests();
  startRefusalTests();
  propertyRefusalTests();
  bufferRefusalTests();
  systemErrorTests();
  mixedTransactions();
  mixedAdmission();
  loadRefusalTests();
  liveRateTests();
  admissionTests();
  if (!failures)
    std::puts("two native sessions PASS: two SelfTests on one core with the aerial 4K Main10 layouts (second straddles 0xC0000000), "
              "interleaved FBDs routed to the right owner with the wake hook, independent closes, late FBDs dropped stale "
              "(after CLOSE ack, after a detach), a malformed FBD errors only its owner and ends its wait early, a system "
              "error quarantines the core with every arena held, and admission: 8 AVC / 10 HEVC8 / 2x 4K by IOVA, the 16-slot "
              "bound with a shrunk layout, 8x 4K30 refused at the 9th by MBPF and 4x 4K60 refused at the 5th by MBPS, "
              "unknown rate as DEFAULT_FPS, quarantine limit 0");
  return failures ? 1 : 0;
}
