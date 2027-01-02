// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Paired START and firmware diagnostics adapted from VideoEncSession.h (UPSTREAM-full-session-1227).
// Client rate control: Copyright (c) 2026 yzddmr6 and contributors (UPSTREAM-low-latency-0102).
// E1 and VT share one HFI state machine. Configure both ports and scratch before sending both STARTs.
// Only a successful reply on each port gives the bitstream slots to Iris.
// The Owner is the decoder's (session::SelfTest's duck type: hw, ops, plan, mem, ids, tx, rx, dma, rep, watchdog words,
// send, packetTrace, drainDebug). Nothing here frees memory: the arena belongs to the V3 owner, as for the decoder.
#pragma once
#include <string.h>
#include "VideoEncode.h"
#include "VideoEncodeDirect.h"
#include "VideoOps.h"
#include "VideoIrq.h"
#include "VideoHfi.h"
#include "VideoSmmu.h"
#include "VideoSession.h"   // SessionArena: the encoder session's own arena backing

namespace pianovideo
{
namespace enc
{
constexpr uint32_t Open = 0x01000003, Close = 0x01000004, Start = 0x01000005, Stop = 0x01000006, Drain = 0x01000007,
                   Resume = 0x01000008, Buffers = 0x01000009;
struct StreamOutput {
  uint64_t timestamp = 0, order = 0;
  uint32_t offset = 0, size = 0;
};
struct FrameRecord {
  uint32_t bytes = 0, picture = 0, offset = 0;
  uint64_t etbUs = 0, ebdUs = 0, fbdUs = 0;
  FrameNals nals;
};
struct Result {
  int error = 0, close = 0;
  unsigned stage = 0, failedStage = 0;
  unsigned etb = 0, ebd = 0, ftb = 0, fbd = 0, empty = 0, idr = 0, sps = 0, pps = 0, slices = 0, badNal = 0;
  uint32_t streamBytes = 0, errorType = 0, errorFlags = 0, errorPort = 0;
  bool drainAck = false, last = false, stopBitstream = false, stopRaw = false, closed = false, truncated = false;
  bool pass() const { return !error && !close && closed && fbd >= etb && etb && idr >= 1 && sps >= 1 && pps >= 1 && !badNal && !truncated; }
};
enum Stage : unsigned { Prepared = 0, Opening, InputConfig, InputStart, OutputConfig, OutputStart, Frames, Draining, Stopping, Closing, Finished };

template <class Owner> class EncodeSelfTest
{
public:
  Owner &o;
  session::Layout &layout;
  Geometry g;
  Settings set;
  Result r;
  int deviceError = 0;
  FrameRecord frames[kMaxFrames] = {};
  unsigned rawFrame[kRaws] = {};
  uint32_t sessionId = 0x56340e01;
  uint8_t *stream = nullptr;   // the export buffer (owner's), the whole Annex B stream in output order
  uint32_t streamCap = 0;
  bool openSent = false, inputStarted = false, outputStarted = false, drainSent = false, closeSent = false, cleanup = false;
  uint32_t stopPending = 0, picture = 0, lastFirmwareProp = 0;
  unsigned unknownProps = 0;
  uint64_t deadline = 0;
  bool streaming = false;
  bool openAck = false, startRawAck = false, startBsAck = false;
  uint64_t outputOrder = 0;
  int (*routeResponse)(void *, Owner &, const uint32_t *, uint32_t) = nullptr;
  void *routeContext = nullptr;
  StreamOutput outputs[kBitstreams];
  // The arena behind this session's layout: the encoder session's own (SessionArena), or its owner's `dma.arena` (host peers).
  const SessionArena *backing = nullptr;
  vsmmu::Tables *inputTables = nullptr;
  bool (*syncInputBank)(Owner &) = nullptr;
  struct RawInput {
    DirectInput *source = nullptr;
    uint64_t timestamp = 0;
    bool restored = false;
  } directRaw[kRaws];

  // Bind after placement. Installation, EBD and CLOSE must all update and
  // invalidate the bank that translates the RAW IOVA.
  void bindInputBank()
  {
    if (layout.pixelBank) {
      inputTables = &o.dma.pixel;
      syncInputBank = [](Owner &core) { return vsmmu::tlbSync(core.ops, core.pixelPlan.cb(), frameLogging()); };
    } else {
      inputTables = &o.tables;
      syncInputBank = [](Owner &core) { return vsmmu::tlbSync(core.ops, core.plan.cb(), frameLogging()); };
    }
  }
  bool rewriteRaw(const session::Buffer &slot, const uint64_t *pages, unsigned count, bool &written)
  {
    unsigned first = 0, leaves = 0;
    const bool ok = session::retargetRaw(*inputTables, layout, slot, backing->arenaPages, pages, count, &first, &leaves);
    written = leaves != 0;
    if (written) o.hw.cleanToPoc(inputTables->cpu + first, uint64_t(leaves) * sizeof(uint64_t));
    return ok;
  }
  bool restoreRaw(const session::Buffer &slot)
  {
    bool written;
    return rewriteRaw(slot, nullptr, 0, written);
  }
  void takeRetiredInputs(RetiredInputs &retired)
  {
    for (unsigned i = 0; i < kRaws; ++i)
      if (directRaw[i].restored) {
        retired.input[i] = directRaw[i].source;
        directRaw[i] = {};
      }
  }
  int restoreDirectInputs()
  {
    // The routes went with the generation: no leaf of today's tables is this session's, and nothing reads its sources.
    if (coreProvenOff(o, generation)) {
      for (auto &input : directRaw)
        if (input.source) input.restored = true;
      return 0;
    }
    bool changed = false, ok = true;
    for (unsigned i = 0; i < kRaws; ++i) {
      if (!directRaw[i].source || directRaw[i].restored) continue;
      if (!r.closed || deviceError) return kErrSmmu;
      auto *slot = layout.find(BufRaw, i);
      if (!slot || !restoreRaw(*slot)) ok = false;
      changed = true;
    }
    if (changed && (!ok || !syncInputBank(o))) return kErrSmmu;
    for (auto &input : directRaw)
      if (input.source) input.restored = true;
    return 0;
  }
  template <class T> static auto peerArena(const T &owner) -> decltype(owner.dma.arena) { return owner.dma.arena; }
  static volatile uint8_t *peerArena(...) { return nullptr; }
  template <class T> static auto peerMixed(const T &owner) -> decltype(owner.dma.mixedArena) { return owner.dma.mixedArena; }
  static bool peerMixed(...) { return false; }
  // The CPU view of one buffer of the session's arena, its first byte (VideoSession.h SessionArena::cpu): a RAW slot the next
  // frame is written into, a Bitstream slot the stream is read back through. Null when none was given for it.
  volatile uint8_t *sessionCpu(const session::Buffer &b) const
  {
    if (backing) return backing->cpu(b);
    volatile uint8_t *base = peerArena(o);
    return base ? base + b.off : nullptr;
  }
  bool sessionMixedArena() const { return backing ? backing->mixed : peerMixed(o); }
  EncodeSelfTest(Owner &owner, session::Layout &l) : o(owner), layout(l), generation(coreGeneration(owner)) {}
  uint32_t generation;   // as the decoder's (VideoSession.h SelfTest): asked before every access and after every wait
  bool coreGone() const { return !coreServes(o, generation); }
  int coreStopped(int cause = kErrHfi) { return deviceError = fail(r.error ? r.error : cause); }

  void stage(Stage s)
  {
    r.stage = s;
    o.hw.stage(80 + int(s), streaming ? "VT encode session" : "E1 encode session");
    if (!streaming) o.hw.note("%s phase %u", streaming ? "VT encode" : "E1", unsigned(s));
  }
  void dumpFwDiag()
  {
    if (coreGone() || !o.mem.uc) return;
    const uint32_t qh = hfi::qhdr(hfi::kDbgq);
    bool drained = false;
    auto drainQ2 = [&] {
      // Use the same boundary for every read, including malformed packet recovery.
      const uint32_t end = o.mem.ld(qh + hfi::kQWrite);
      uint32_t bytes = 0;
      while (!hfi::read(o.mem, hfi::kDbgq, o.tx, sizeof o.tx, &bytes, [&] { o.hw.barrier(); }, &end)) {
        char *line = reinterpret_cast<char *>(o.tx) + 16;
        if (!hfi::debugText(o.tx, bytes, line, sizeof o.tx - 16)) continue;
        while (*line) {
          // Leave room for the prefix in the driver's 480-byte log line.
          const size_t chunk = strnlen(line, 400);
          o.hw.note("encoder fw-dbg level %08x [%.*s]", o.tx[1], int(chunk), line);
          line += chunk;
          drained = true;
        }
      }
    };
    drainQ2();
    // MSGQ may publish an error before Q2 publishes its diagnostic text.
    o.hw.sleepMs(2);
    drainQ2();
    if (!drained) {
      o.hw.note("encoder fw-dbg empty q2 r=%u w=%u", o.mem.ld(qh + hfi::kQRead), o.mem.ld(qh + hfi::kQWrite));
    }
    o.hw.barrier();
    char line[160];
    hfi::sfrText(o.mem, line, sizeof line);
    if (line[0]) o.hw.note("encoder SFR size %u [%s]", o.mem.ld(kSfrOffset), line);
  }

  int debugConfig()
  {
    // SM8750 Iris 3.5 system DEBUG_CONFIG and DEBUG_LOG_LEVEL (ERROR | FATAL | HIGH on Q2).
    const uint32_t cfg = 0, level = 0x0b;
    hfi::begin(o.tx, 0, o.ids);
    hfi::add(o.tx, 0x0300000a, 0, PayloadEnum, &cfg, 1, o.ids);
    hfi::add(o.tx, 0x0300000b, 0, PayloadEnum, &level, 1, o.ids);
    const int rc = o.send(o.tx[0], "encoder debug");
    return rc ? fail(rc) : 0;
  }
  int fail(int code, uint32_t type = 0, uint32_t flags = 0, uint32_t port = 0)
  {
    if (!r.error) {
      r.error = code; r.failedStage = r.stage; r.errorType = type; r.errorFlags = flags; r.errorPort = port;
      o.hw.note("E1 first-error %d stage %u session %08x type %08x flags %08x port %u ETB %u EBD %u FBD %u drain %u/%u/%u",
                code, r.stage, sessionId, type, flags, port, r.etb, r.ebd, r.fbd, unsigned(drainSent), unsigned(r.drainAck), unsigned(r.last));
      if (openSent) dumpFwDiag();
    }
    return code;
  }
  int tx(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const uint32_t *data = nullptr, unsigned words = 0,
         bool systemOpen = false)
  {
    if (coreGone()) return coreStopped();
    if (words > hfi::kBufferWords - 16) return fail(kErrHfi);
    hfi::begin(o.tx, systemOpen ? 0 : sessionId, o.ids);
    hfi::add(o.tx, type, flags, payload, data, words, o.ids, port);
    if (!streaming)
      o.hw.note("E1 TX stage %u header %u packet %u type %08x port %u flags %08x payload %u words %u%s%08x", r.stage, o.tx[2], o.tx[13],
                type, port, flags, payload, words, words ? " v0 " : " - ", words ? data[0] : 0);
    const int rc = o.send(o.tx[0], "E1-session");
    return rc ? fail(rc, type, flags, port) : 0;
  }
  int props(const Script &s)
  {
    for (unsigned i = 0; i < s.n; ++i) {
      const Prop &p = s.p[i];
      if (tx(p.id, 0, p.port, p.payload, p.v, p.words)) return r.error;
    }
    return 0;
  }
  int buffer(session::Buffer &b, uint32_t dataSize = 0, uint64_t timestamp = 0)
  {
    if (!b.size || b.size > b.capacity || b.queued || b.pendingRelease || dataSize > b.size) return fail(kErrHfi, Buffers);
    const uint32_t v[16] = {b.type, b.index, b.iova(), 0, 0, b.size, 0, dataSize, uint32_t(timestamp), uint32_t(timestamp >> 32),
                            kHostNonSecure, 0, 0, 0, 0, 0};
    b.queued = true;
    b.released = false;
    const int rc = tx(Buffers, kHfiHostIntr, b.port, PayloadStructure, v, 16);
    if (rc) b.queued = false;
    return rc;
  }
  bool validate(const uint32_t *b, uint32_t bytes) const
  {
    if (bytes < 64 || bytes > kHfiCorePacketBytes || (bytes & 3) || b[0] != bytes || !b[7] || b[7] > (bytes - 32) / 32) return false;
    uint32_t at = 32;
    for (unsigned i = 0; i < b[7]; ++i) {
      if (at > bytes || bytes - at < 32) return false;
      const uint32_t *p = b + at / 4;
      if (p[0] < 32 || (p[0] & 3) || p[0] > bytes - at || p[4] > 2) return false;
      at += p[0];
    }
    return at == bytes;
  }
  void completion(const uint32_t *p)
  {
    // BUFFER notifications can omit the SUCCESS bit, including during STOP.
    if ((p[2] & kHfiFwSessionError) || (p[3] && (p[3] != PayloadStructure || p[0] < 32 + 4 * 16))) {
      fail(kErrHfi, Buffers, p[2], p[4]);
      return;
    }
    if (!p[3]) return;   // No descriptor and no queue ownership change.
    const uint32_t *v = p + 8;
    session::Buffer *b = layout.find(v[0], v[1]);
    if (!streaming)
      o.hw.note("E1 completion type %u index %u port %u iova %08x size %u data-offset %u data-size %u timestamp %08x%08x flags %08x "
                "picture %08x", v[0], v[1], p[4], v[2], v[5], v[6], v[7], v[9], v[8], v[10], picture);
    if (!b || b->port != p[4] || v[2] != b->iova() || v[3] || v[4] || v[5] > b->size || v[6] > v[5] || v[7] > v[5] - v[6]) {
      fail(kErrHfi, Buffers, p[2], p[4]);
      return;
    }
    if (!b->queued) {
      // An internal buffer handed back at CLOSE is not ours to reuse; anything else unexpected is a protocol error.
      if (!cleanup) fail(kErrHfi, Buffers, p[2], p[4]);
      return;
    }
    // ARP lives outside both port buffer tables. A buffer reply does not
    // release its session backing. Keep ownership until a successful CLOSE.
    if (b->type == BufArp) return;

    const uint64_t now = o.hw.nowUs();
    if (b->type == BufRaw) {
      // Iris matches RAW returns by buffer index and uses the timestamp on BITSTREAM returns.
      if (b->index >= g.rawSlots || (!streaming && rawFrame[b->index] >= r.etb) || (streaming && v[6])) {
        fail(kErrHfi, Buffers, p[2], p[4]);
        return;
      }
      b->queued = false;
      if (!streaming) frames[rawFrame[b->index]].ebdUs = now;
      ++r.ebd;
      auto &input = directRaw[b->index];
      if (input.source && !cleanup) {
        input.restored = restoreRaw(*b) && syncInputBank(o);
        if (!input.restored) fail(kErrSmmu, Buffers, p[2], p[4]);
      }
      return;
    }
    if (b->type != BufBitstream) {
      b->queued = false;
      if (!cleanup) fail(kErrHfi, Buffers, p[2], p[4]);
      return;
    }
    if (v[10] & kFlagLast) {
      if (!drainSent) { fail(kErrHfi, Buffers, v[10], p[4]); return; }
      r.last = true;
    }
    if (!v[7]) {
      b->queued = false;
      ++r.empty;
      // DRAIN_LAST can also arrive in a later message. Return this slot,
      // but never count an empty descriptor as a picture or as LAST.
      if (!drainSent && !cleanup) fail(kErrHfi, Buffers, v[10], p[4]);
      return;
    }
    if (streaming) {
      if (b->index >= kBitstreams || outputs[b->index].size) { fail(kErrHfi, Buffers, p[2], p[4]); return; }
      b->queued = false;
      outputs[b->index] = {uint64_t(v[8]) | uint64_t(v[9]) << 32, ++outputOrder, v[6], v[7]};
      ++r.fbd;
      return;
    }
    const unsigned f = frameIndex(uint64_t(v[8]) | uint64_t(v[9]) << 32, set.fps);
    if (f >= r.etb || frames[f].bytes) {
      fail(kErrHfi, Buffers, p[2], p[4]);
      return;
    }
    b->queued = false;
    ++r.fbd;
    FrameRecord &rec = frames[f];
    const volatile uint8_t *base = sessionCpu(*b);
    if (!base) { fail(kErrNoMemory, Buffers); return; }
    const volatile uint8_t *data = base + v[6];
    // The firmware owned this slot through FBD. No CPU writes are allowed while it is queued.
    if (sessionMixedArena()) o.hw.invalidateFromPoc(const_cast<const uint8_t *>(data), v[7]);
    else o.hw.barrier();
    // Copy out first (the buffer goes back to the firmware below), then classify the copy.
    const uint32_t at = r.streamBytes;
    uint32_t kept = 0;
    if (stream && at < streamCap) {
      kept = v[7] <= streamCap - at ? v[7] : streamCap - at;
      for (uint32_t i = 0; i < kept; ++i) stream[at + i] = data[i];
      r.streamBytes += kept;
    }
    if (kept != v[7]) r.truncated = true;
    rec.bytes = v[7];
    rec.picture = picture;
    rec.offset = at;
    rec.fbdUs = now;
    if (kept == v[7] && stream) rec.nals = classify(stream + at, kept);
    r.sps += rec.nals.sps;
    r.pps += rec.nals.pps;
    r.idr += rec.nals.idr;
    r.slices += rec.nals.slice;
    r.badNal += rec.nals.bad;
    o.hw.note("E1 FBD frame %u bytes %u picture %08x NAL sps %u pps %u idr %u slice %u other %u bad %u etb-to-fbd-us %llu", f,
              v[7], picture, rec.nals.sps, rec.nals.pps, rec.nals.idr, rec.nals.slice, rec.nals.other, unsigned(rec.nals.bad),
              (unsigned long long)(now - rec.etbUs));
    picture = 0;
    if (!r.last && !cleanup && !r.error && !buffer(*b)) ++r.ftb;
  }
  int receive(const uint32_t *b, uint32_t bytes)
  {
    if (!validate(b, bytes)) return fail(kErrHfi);
    for (unsigned at = 32; at < bytes; at += b[at / 4]) {
      const uint32_t *p = b + at / 4;
      if ((p[2] & 8) || (p[1] > 0x05000000 && p[1] < 0x05ffffff)) {
        deviceError = session::systemResponseError(o);
        return fail(deviceError, p[1], p[2], p[4]);
      }
    }
    if (!b[1]) return 0;   // a system message with no error: nothing outstanding
    if (b[1] != sessionId || r.closed) return fail(kErrHfi, 0, b[1]);
    // Errors, then info, then properties (the picture type precedes its buffer), then commands: the decoder's four passes.
    for (unsigned pass = 0; pass < 4; ++pass)
      for (unsigned at = 32; at < bytes; at += b[at / 4]) {
        const uint32_t *p = b + at / 4;
        const uint32_t type = p[1], flags = p[2], port = p[4];
        if (pass == 0) {
          if ((flags & kHfiFwSessionError) || (type > 0x04000000 && type < 0x04ffffff)) {
            // A prepared encoder invalidated before its first frame can decline idle STOP.
            // CLOSE must still fence the entire session before releasing its DMA.
            if (!(cleanup && !r.etb && (type == Stop || (type > 0x04000000 && type < 0x04ffffff))))
              fail(kErrHfi, type, flags, port);
          }
          continue;
        }
        const bool kind = pass == 1 ? (type > 0x06000000 && type < 0x06ffffff)
                          : pass == 2 ? (type > 0x03000000 && type < 0x03ffffff)
                                      : (type > 0x01000000 && type < 0x01ffffff);
        if (!kind) continue;
        if (!streaming)
          o.hw.note("E1 RX pass %u stage %u packet %u type %08x port %u flags %08x bytes %u%s%08x", pass, r.stage, p[5], type, port, flags,
                    p[0], p[0] >= 36 ? " v0 " : " - ", p[0] >= 36 ? p[8] : 0);
        if (pass == 1) {
          if (type == 0x06000001 || type == 0x06000002 || type == 0x06000004) fail(kErrHfi, type, flags, port);
          else if (type == 0x06000006) {
            if (!drainSent) fail(kErrHfi, type);
            else r.last = true;
          }
        } else if (pass == 2) {
          if (p[0] < 36) continue;
          if (type == PropPictureType) picture = p[8];
          else { ++unknownProps; lastFirmwareProp = type; }
        } else if (type == Buffers) {
          completion(p);
        } else if (streaming && type == Open) {
          if (!openSent || port || !(flags & kHfiFwSuccess) || (flags & kHfiFwSessionError))
            fail(kErrHfi, type, flags, port);
          else openAck = true;
        } else if (type == Start) {
          if (!(flags & kHfiFwSuccess) || (flags & kHfiFwSessionError)) fail(kErrHfi, type, flags, port);
          else if (port == PortRaw && inputStarted) startRawAck = true;
          else if (port == PortBitstream && outputStarted) startBsAck = true;
        } else if (type == Drain) {
          if (!drainSent || port != PortRaw || !(flags & 1)) fail(kErrHfi, type, flags, port);
          else r.drainAck = true;
        } else if (type == Stop) {
          if (stopPending != port || (!(flags & kHfiFwSuccess) && !(cleanup && !r.etb))) fail(kErrHfi, type, flags, port);
          else {
            (port == PortBitstream ? r.stopBitstream : r.stopRaw) = true;
            stopPending = 0;
          }
        } else if (type == Close) {
          if (!closeSent || port || !(flags & kHfiFwSuccess) || (flags & kHfiFwSessionError)) fail(kErrHfi, type, flags, port);
          else r.closed = true;
        }
      }
    return r.error;
  }
  int receiveRouted(const uint32_t *b, uint32_t bytes) { return receive(b, bytes); }
  int pump()
  {
    if (coreGone()) return coreStopped();
    if (deviceError) return deviceError;
    const uint32_t irq = o.ops.rd(kIris + kWrapperIntrStatus);
    ++o.watchdogSamples;
    o.watchdogSeen |= irq & (1u << 3);
    o.watchdogSeen |= vidirq::watchdog(o.hw);   // the ISR's A2H-watchdog sticky (0 on polled Hw models)
    if (o.watchdogSeen) return deviceError = fail(kErrWatchdog);
    if (const int fault = session::pollFault(o, sessionId)) return deviceError = fail(fault);
    int rc = 0;
    for (unsigned n = 0; n < 64; ++n) {
      uint32_t bytes = 0;
      const int read = hfi::read(o.mem, hfi::kMsgq, o.rx, sizeof o.rx, &bytes, [this] { o.hw.barrier(); });
      if (read == 1) break;
      if (read) { rc = fail(kErrHfi); break; }
      o.packetTrace("RX", ++o.rxEvents, o.rx, bytes);
      const bool foreign = routeResponse && o.rx[1] && (o.rx[1] != sessionId || r.closed);
      const int routed = foreign ? routeResponse(routeContext, o, o.rx, bytes) : 1;
      if (const int got = routed == 1 ? receive(o.rx, bytes) : routed) rc = got;
      if (rc == kErrSysError) deviceError = rc;
      if (deviceError) return deviceError;
    }
    o.drainDebug();
    if (o.hw.nowUs() >= deadline && !cleanup) rc = fail(kErrHfiTimeout);
    return rc ? rc : cleanup ? 0 : r.error;
  }
  template <class Done> int wait(Done done, unsigned ms = 1000)
  {
    const uint64_t until = o.hw.nowUs() + uint64_t(ms) * 1000;
    uint32_t wake = vidirq::gen(o.hw);   // armed before the first pump: a kick during it ends the next wait
    for (;;) {
      const int rc = pump();
      if (deviceError || (rc && !cleanup)) return rc;
      if (done()) return 0;
      const uint64_t nowUs = o.hw.nowUs();
      if (nowUs >= until) {
        vidirq::miss(o.hw);   // the whole budget ran out: one missed interrupt; the Hw's guard may retire the line
        if (r.stage == OutputStart) return fail(kErrHfiTimeout, Start, 0, startRawAck ? PortBitstream : PortRaw);
        return fail(kErrHfiTimeout);
      }
      vidirq::wait(o.hw, wake, uint32_t((until - nowUs + 999) / 1000));
      wake = vidirq::gen(o.hw);
    }
  }
  int consumed()
  {
    const uint64_t fence = o.mem.commandWordsWritten;
    return wait([this, fence] { return hfi::commandConsumed(o.mem, fence); });
  }
  session::Buffer *freeRaw(unsigned first)
  {
    for (unsigned i = 0; i < g.rawSlots; ++i) {
      const unsigned index = (first + i) % g.rawSlots;
      session::Buffer *b = layout.find(BufRaw, index);
      if (b && !b->queued && !directRaw[index].source) return b;
    }
    return nullptr;
  }
  int internals(bool input)
  {
    for (uint32_t type : kInternalOrder) {
      if ((type == BufVpss) != input) continue;
      session::Buffer *b = layout.find(type, 0);
      if (!b) {
        if (type == BufVpss) continue;   // no scaling: VPSS is 0 bytes and not queued (Linux skips a 0-size buffer)
        return fail(kErrNoMemory);
      }
      if (type == BufComv && tx(PropComvCount, 0, PortBitstream, PayloadU32, &ComvCountValue, 1)) return r.error;
      if (buffer(*b)) return r.error;
    }
    return 0;
  }
  static constexpr uint32_t ComvCountValue = ComvCount;
  int startSession()
  {
    if (!g.width || !admitted(set) || (!streaming && set.codec != CodecEncodeAvc)) return fail(kErrArgument);
    if (!streaming) o.hw.note("E1 encode %ux%u stride %u scanlines %u uv %u raw %u bitstream %u coded %ux%u fps %u bitrate %u gop %u frames %u profile %u "
              "level %u arena %u entries %u", g.width, g.height, g.stride, g.scanlines, g.uvOffset, g.rawBytes, g.bitstreamBytes,
              g.codedWidth, g.codedHeight, set.fps, set.bitrate, set.gop, set.frames, set.profile, set.level, layout.bytes, layout.used);
    if (!streaming) o.hw.note("E1 internal BIN %u COMV %u NON_COMV %u LINE %u DPB %u VPSS %u (iris_vpu33_buf_size at the pin)", g.internal.bin,
              g.internal.comv, g.internal.nonComv, g.internal.line, g.internal.dpb, g.internal.vpss);
    deadline = o.hw.nowUs() + 10000000;
    stage(Opening);
    const uint32_t codec = set.codec;
    if (coreGone()) return coreStopped();
    if (debugConfig()) return r.error;
    if (tx(Open, kHfiHostIntr | kHfiHostResponse, PortNone, PayloadU32, &sessionId, 1, true)) return r.error;
    openSent = true;
    if (streaming ? wait([this] { return openAck; }) : consumed()) return r.error;
    if (tx(PropCodec, 0, PortNone, PayloadEnum, &codec, 1)) return r.error;
    stage(InputConfig);
    const uint32_t color = streaming ? colorInfo(set.transfer, set.primaries, set.matrixCoeff, set.fullRange)
                                     : kColorInfoUnspecified;
    if (props(inputConfig(g, color))) return r.error;
    stage(OutputConfig);
    if (props(outputConfig(g, set)) || props(capabilities(set, g))) return r.error;
    session::Buffer *arp = layout.find(BufArp, 0);
    if (!arp) return fail(kErrNoMemory);
    if (buffer(*arp) || internals(true) || internals(false)) return r.error;
    // START can reply in either order. The sent bits drive STOP on partial failure.
    stage(InputStart);
    if (tx(Start, kHfiHostIntr | kHfiHostResponse, PortRaw, 0)) return r.error;
    inputStarted = true;
    stage(OutputStart);
    if (tx(Start, kHfiHostIntr | kHfiHostResponse, PortBitstream, 0)) return r.error;
    outputStarted = true;
    // SM8750 VideoEncSession::kCmdWaitMs, one budget for the pair.
    if (wait([this] { return startRawAck && startBsAck; }, 2000)) return r.error;
    for (unsigned i = 0; i < kBitstreams; ++i) {
      session::Buffer *b = layout.find(BufBitstream, i);
      if (!b) return fail(kErrNoMemory);
      if (buffer(*b)) return r.error;
      ++r.ftb;
    }
    stage(Frames);
    if (streaming) deadline = UINT64_MAX; // VT owns per-request and progress deadlines.
    return 0;
  }
  int submitStream(const uint8_t *raw, uint32_t size, uint64_t timestamp, const FrameControl &frame = {},
                   DirectInput **direct = nullptr)
  {
    if (r.error) return r.error;
    if (!streaming || !outputStarted || drainSent || size != g.rawBytes || (!raw && (!direct || !*direct))) return kErrArgument;
    auto *slot = freeRaw(0);
    if (!slot) return 1;
    if (direct) {
      auto *source = *direct;
      if (!inputTables || !syncInputBank || !backing || !source || !source->cpu || !source->release ||
          !source->count || uint64_t(source->count) * 4096 != size)
        return kCopyRawInput;
      bool written;
      const bool walk = rewriteRaw(*slot, source->pages, source->count, written);
      if (!written) return kCopyRawInput;
      // Even if the walk or TLB sync failed, a translation may name the new pages. Keep the source and
      // arena wired until CLOSE and a confirmed restore. This slot must never take the copy fallback.
      directRaw[slot->index] = {source, timestamp, false};
      *direct = nullptr;
      if (!walk || !syncInputBank(o)) return fail(kErrSmmu, Buffers);
      o.hw.cleanToPoc(source->cpu, size);
    } else {
      volatile uint8_t *base = sessionCpu(*slot);
      if (!base) return fail(kErrNoMemory);
      session::copyToArena(base, raw, size);
      if (sessionMixedArena()) o.hw.cleanToPoc(const_cast<const uint8_t *>(base), size);
      else o.hw.barrier();
    }
    // Arm the requests only after claiming a RAW slot. Backpressure must not
    // change firmware state or apply them to another frame.
    const uint32_t sync = SyncWithoutHeader, qp = packedQp(frame.qp), mark = uint32_t(frame.markLtr);
    if ((frame.key && tx(PropRequestSyncFrame, 0, PortRaw, PayloadEnum, &sync, 1)) ||
        (frame.qp && set.rc == RcOff && tx(PropFrameQp, 0, PortRaw, Payload32Packed, &qp, 1))) return r.error;
    if (frame.layers && frame.layers != set.layers) {
      if (tx(PropLayerCount, 0, PortBitstream, PayloadU32, &frame.layers, 1)) return r.error;
      set.layers = frame.layers;
    }
    if ((frame.markLtr >= 0 && tx(PropLtrMark, 0, PortRaw, PayloadU32, &mark, 1)) ||
        (frame.useLtr && tx(PropLtrUse, 0, PortRaw, PayloadU32, &frame.useLtr, 1))) return r.error;
    const int rc = buffer(*slot, size, timestamp);
    if (!rc) ++r.etb;
    return rc;
  }
  // Between two pictures the firmware takes a new rate and key frame distance: the pin marks BITRATE, BITRATE_PEAK and
  // GOP_SIZE dynamic on the RAW port (iris_hfi_gen2.c). The rate control mode is the stream's own.
  int retuneStream(uint32_t bitrate, uint32_t peak, uint32_t gop)
  {
    if (r.error) return r.error;
    auto next = set;
    next.bitrate = bitrate;
    next.peak = peak;
    next.gop = gop;
    if (!streaming || !outputStarted || drainSent || !admitted(next)) return kErrArgument;
    const uint32_t ceiling = next.peak > next.bitrate ? next.peak : next.bitrate;
    // With rate control off the firmware has nothing to spend a rate on.
    if ((next.bitrate != set.bitrate && next.rc != RcOff && tx(PropTotalBitrate, 0, PortRaw, PayloadU32, &next.bitrate, 1)) ||
        (next.rc == RcCbrCfr && (next.bitrate != set.bitrate || next.peak != set.peak) &&
         tx(PropPeakBitrate, 0, PortRaw, PayloadU32, &ceiling, 1)) ||
        (next.gop != set.gop && tx(PropMaxGopFrames, 0, PortRaw, PayloadU32, &next.gop, 1))) return r.error;
    set = next;
    return 0;
  }
  int takeStream(uint8_t *out, uint32_t cap, uint32_t &size, uint64_t &timestamp)
  {
    if (r.error) return r.error;
    unsigned index = kBitstreams;
    for (unsigned i = 0; i < kBitstreams; ++i)
      if (outputs[i].size && (index == kBitstreams || outputs[i].order < outputs[index].order)) index = i;
    if (index == kBitstreams) return 1;
    const auto ready = outputs[index];
    // A BITSTREAM return can precede its RAW return. Keep the source owned through EBD before the client sees its sample.
    for (const auto &input : directRaw)
      if (input.source && input.timestamp == ready.timestamp) return 1;
    auto *slot = layout.find(BufBitstream, index);
    if (!slot || slot->queued || !out || ready.size > cap ||
        ready.offset > slot->size || ready.size > slot->size - ready.offset) return fail(kErrHfi, Buffers);
    const volatile uint8_t *base = sessionCpu(*slot);
    if (!base) return fail(kErrNoMemory, Buffers);
    const volatile uint8_t *data = base + ready.offset;
    if (sessionMixedArena()) o.hw.invalidateFromPoc(const_cast<const uint8_t *>(data), ready.size);
    else o.hw.barrier();
    using Word = uint64_t __attribute__((may_alias));
    uint32_t i = 0;
    for (; i < ready.size && (uintptr_t(data + i) & 7); ++i) out[i] = data[i];
    for (; ready.size - i >= sizeof(Word); i += sizeof(Word)) {
      const Word word = *reinterpret_cast<const volatile Word *>(data + i);
      memcpy(out + i, &word, sizeof word);
    }
    for (; i < ready.size; ++i) out[i] = data[i];
    size = ready.size;
    timestamp = ready.timestamp;
    outputs[index] = {};
    return r.last ? 0 : buffer(*slot);
  }
  int drainStream()
  {
    if (r.error) return r.error;
    if (drainSent) return kErrArgument;
    drainSent = true;
    return tx(Drain, 7, PortRaw, 0);
  }
  bool streamDrained() const
  {
    return r.drainAck && r.last && r.etb == r.ebd;
  }
  int resumeStream()
  {
    if (!streamDrained() || r.error) return kErrHfi;
    // Refill returned output slots once LAST and every RAW return are fenced.
    for (unsigned i = 0; i < kBitstreams; ++i) {
      auto *slot = layout.find(BufBitstream, i);
      if (!slot || outputs[i].size) return fail(kErrHfi, Buffers);
    }
    // Gen2 queues both RESUMEs without waiting for per-port replies. Like
    // the decoder, accept asynchronous notifications. Pass 0 still catches
    // firmware errors. Fence command consumption before requeuing buffers.
    if (tx(Resume, 3, PortRaw, PayloadU32, &Drain, 1) ||
        tx(Resume, 3, PortBitstream, PayloadU32, &Drain, 1)) return r.error;
    if (const int rc = consumed()) return rc;
    drainSent = r.drainAck = r.last = false;
    for (unsigned i = 0; i < kBitstreams; ++i) {
      auto &slot = *layout.find(BufBitstream, i);
      if (!slot.queued && buffer(slot)) return r.error;
    }
    return 0;
  }
  int transaction()
  {
    if (startSession()) return r.error;
    for (unsigned f = 0; f < set.frames; ++f) {
      session::Buffer *raw = nullptr;
      if (wait([this, f, &raw] { return (raw = freeRaw(f % kRaws)) != nullptr; }, 2000)) return r.error;
      volatile uint8_t *base = sessionCpu(*raw);
      if (!base) return fail(kErrNoMemory);
      pattern(g, f, [base](uint32_t at, uint8_t v) { base[at] = v; });
      // Publish the payload before ETB gives Iris permission to read it.
      if (sessionMixedArena()) o.hw.cleanToPoc(const_cast<const uint8_t *>(base), g.rawBytes);
      else o.hw.barrier();
      frames[f].etbUs = o.hw.nowUs();
      deadline = o.hw.nowUs() + 5000000;
      if (buffer(*raw, g.rawBytes, frameNs(f, set.fps))) return r.error;
      rawFrame[raw->index] = f;
      ++r.etb;
      if (pump() && r.error) return r.error;
    }
    stage(Draining);
    drainSent = true;
    deadline = o.hw.nowUs() + 5000000;
    if (tx(Drain, 7, PortRaw, 0) || wait([this] { return r.fbd >= r.etb && r.ebd >= r.etb && r.drainAck && r.last; }, 5000))
      return r.error;
    o.hw.note("E1 frame gate PASS ETB %u EBD %u FTB %u FBD %u empty %u IDR %u SPS %u PPS %u slices %u bytes %u", r.etb, r.ebd, r.ftb,
              r.fbd, r.empty, r.idr, r.sps, r.pps, r.slices, r.streamBytes);
    return 0;
  }
  int shutdown()
  {
    // As with native decode, keep DMA and skip further HFI after a device-level failure.
    if (deviceError) return deviceError;
    cleanup = true;
    int rc = 0;
    auto step = [&](uint32_t port, bool &done, bool started) {
      if (!started || deviceError) return;
      stopPending = port;
      int got = tx(Stop, 7, port, 0);
      if (!got) got = wait([&done] { return done; });
      if (got && !rc) rc = got;
    };
    stage(Stopping);
    step(PortBitstream, r.stopBitstream, outputStarted);
    step(PortRaw, r.stopRaw, inputStarted);
    if (openSent && !deviceError) {
      stage(Closing);
      closeSent = true;
      int got = tx(Close, 7, PortNone, 0);
      if (!got) got = wait([this] { return r.closed; });
      if (got && !rc) rc = got;
    }
    if (const int late = pump(); late && !rc) rc = late;
    r.close = rc;
    // CLOSE acknowledges session-wide DMA quiescence, including ARP. The owner
    // keeps its arena mapped and quarantines it on any error.
    if (r.closed && !deviceError)
      for (unsigned i = 0; i < layout.used; ++i) layout.buf[i].queued = false;
    unsigned queued = 0;
    for (unsigned i = 0; i < layout.used; ++i) queued += layout.buf[i].queued;
    if (!streaming || !r.closed || r.close) o.hw.note("E1 session end closed %u close-error %d stop %u/%u queued-at-close %u arena-retained 1 unknown-props %u last-prop %08x",
              unsigned(r.closed), r.close, unsigned(r.stopBitstream), unsigned(r.stopRaw), queued, unknownProps, lastFirmwareProp);
    stage(Finished);
    return rc;
  }
  int run()
  {
    const int rc = transaction();
    shutdown();
    for (unsigned f = 0; f < r.etb; ++f)
      if (frames[f].bytes)
        o.hw.note("E1 frame %u bytes %u picture %08x encode-us %llu", f, frames[f].bytes, frames[f].picture,
                  (unsigned long long)(frames[f].fbdUs - frames[f].etbUs));
    o.hw.note("E1 result %s error %d stage %u failed-stage %u close %d ETB %u EBD %u FBD %u IDR %u SPS %u PPS %u slices %u bad-nal %u "
              "bytes %u truncated %u", r.pass() ? "PASS" : "FAIL", r.error, r.stage, r.failedStage, r.close, r.etb, r.ebd, r.fbd, r.idr,
              r.sps, r.pps, r.slices, r.badNal, r.streamBytes, unsigned(r.truncated));
    return rc ? rc : r.error ? r.error : r.close;
  }
};
} // namespace enc
} // namespace pianovideo
