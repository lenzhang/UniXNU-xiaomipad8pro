// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// V4/V5: one bounded AVC transaction over the verified V3 owner.
// The caller supplies bytes, session ID and token. RAW stays leased until the consumer finishes.
// Protocol facts: Linux iris gen2/VPU35 at the pin in UPSTREAM; UniXNU-sheng used as a read-only sequence reference.
#pragma once
#include <string.h>
#include "VideoOps.h"
#include "VideoDecodeControls.h"
#include "VideoTiming.h"
#include "VideoSmmu.h"
#include "VideoHfi.h"
#include "VideoBuffers.h"
#include "VideoFixture.h"
#include "VideoCompletionTrace.h"
#include "VideoDiagnostics.h"
#include "VideoIrq.h"
#include "VideoLifecycle.h"
#include "vt/PianoVideoVTContract.h"   // auCapBytes: the native submit's one-AU bound
namespace pianovideo
{
namespace enc { struct Geometry; }
// One session's arena backing: the owner that frees it (PianoVideo.cpp's ArenaBacking, or whatever a host model uses), its page
// list and the CPU views of its buffers. VideoBringup.h allocates it per session and maps it through the core's tables
// (VideoArena.h). It belongs to the session that opened it (PianoVideo.cpp's NativeOwner or encoder transaction), never to
// the core: the core keeps the UC region, the queues and the tables, and two live sessions have two of these.
struct SessionArena {
  void *owner = nullptr;
  bool mixed = false;   // the arena as VM pages behind copyback CPU views (cache-maintained by SelfTest)
  uint32_t arenaBytes = 0;
  // The CPU views are one of two kinds. A backing with one alias of the whole arena names it in `arena` (the host models). An
  // arena on physical pages has none (REA-arena-kernel-va §3: PianoVideo.cpp's page-list backing): its owner answers the view
  // of one CPU-touched buffer through `view`, the buffer's kernel mapping taken on request, null for any other buffer and when
  // the kernel map has no room for it.
  volatile uint8_t *arena = nullptr;
  volatile uint8_t *(*view)(void *owner, const session::Buffer &b) = nullptr;
  // The session reads its pictures back through the CPU (copy-out), so every RAW slot of its layout is CPU-touched. False only
  // for a direct-output session, and decided before its arena is leased.
  bool copyOut = true;
  bool scatterRaw = false; // Native decode reads RAW through the wired pages' linear aliases.
  uint64_t *arenaPages = nullptr; // CPU metadata owned with the prepared buffers, not KC static __DATA
  explicit operator bool() const { return arena || view; }
  // The CPU view of one buffer's first byte, or null when the backing gave it none: nothing may be read or written there.
  volatile uint8_t *cpu(const session::Buffer &b) const {
    if (b.surfaceOnly) return nullptr;
    return arena ? arena + b.off : view ? view(owner, b) : nullptr;
  }
};
// A session's memory: its IOVA-placed buffer layout and the arena behind it, allocated together and retired together.
struct SessionMemory {
  // What the core's prepareLayout builds for the session (VideoBringup.h): the codec selection of its validated format.
  // The session's own input, never a field of the core: two sessions prepare under the core-operation lock, each from its own.
  struct Selection {
    uint32_t avcWidth = 0, avcHeight = 0;   // the coded size; zero preserves the legacy qualification
    bool hevc = false, vp9 = false, av1 = false;
    uint32_t bitdepth = 8;
    unsigned inputs = stream::DefaultInputs;
    unsigned minDpb = 0;
    unsigned rawSlots = 0;   // direct output: the RAW slot pool (Layout::rawSlots); 0 keeps the copy layout's four
  } selection;
  const enc::Geometry *encoding = nullptr;
  uint32_t encoderId = 0;   // retained with the arena's diagnostic ranges
  session::Layout layout;
  SessionArena arena;
  uint32_t generation = 0;   // the core generation whose tables map the arena (VideoLifecycle.h)
};
namespace session
{
// CPU staging to the arena may target a write-combined mapping. Keep
// volatile stores aligned and preserve exact AU ends. The caller owns
// cache publication and ordering before handing the buffer to firmware.
inline void copyToArena(volatile uint8_t *dst, const uint8_t *src, uint32_t bytes)
{
  using Word = uint64_t __attribute__((may_alias));
  uint32_t i = 0;
  for (; i < bytes && (uintptr_t(dst + i) & 7); ++i) dst[i] = src[i];
  for (; bytes - i >= sizeof(Word); i += sizeof(Word)) {
    Word word;
    memcpy(&word, src + i, sizeof word);
    *reinterpret_cast<volatile Word *>(dst + i) = word;
  }
  for (; i < bytes; ++i) dst[i] = src[i];
}

// The stream submit copies a whole AU into one Bitstream slot; both AU caps must always fit the slot size.
static_assert(vtcontract::kMaxAuBytes <= kStreamInputBytes, "wide AU cap must fit a Bitstream slot");
constexpr uint32_t Open = 0x01000003, Close = 0x01000004, Start = 0x01000005, Stop = 0x01000006, Drain = 0x01000007, Resume = 0x01000008,
                   Buffers = 0x01000009, Subscribe = 0x0100000b, Settings = 0x0100000c;
template <class Core>
int latchedCoreFault(const Core &core)
{
  if constexpr (requires { core.coreFault; }) return core.coreFault;
  return 0;
}
// Transactions also run against single-bank peers in host tests. The resident
// core owns the two context routes and the attribution of faults to their IOVAs.
template <class Core>
int pollFault(Core &core, uint32_t sid)
{
  if (const int rc = latchedCoreFault(core)) return rc;
  if constexpr (requires { core.checkFault(false, sid); }) {
    return core.checkFault(false, sid);
  } else {
    core.rep.fsr |= core.ops.rd(kSmmu + core.plan.cb() + vsmmu::kFsr) & vsmmu::kFsrFaults;
    return core.rep.fsr ? kErrFault : kOk;
  }
}
// Stale messages have no codec owner. Only their boundaries are needed to scan for a system error.
inline bool responseFramed(const uint32_t *b, uint32_t bytes)
{
  if (!b || bytes < 64 || bytes > kHfiCorePacketBytes || (bytes & 3) || b[0] != bytes || !b[7] || b[7] > (bytes - 32) / 32)
    return false;
  uint32_t at = 32;
  for (unsigned i = 0; i < b[7]; ++i) {
    if (bytes - at < 32) return false;
    const uint32_t length = b[at / 4];
    if (length < 32 || (length & 3) || length > bytes - at) return false;
    at += length;
  }
  return at == bytes;
}
template <class Core>
int systemResponseError(Core &core)
{
  if constexpr (requires { core.quarantine(kErrSysError); }) core.quarantine(kErrSysError);
  return kErrSysError;
}
constexpr uint32_t kSessionId = 0x56340001, kTimestamp = 1000000;
constexpr uint32_t kPscIds[10] = {0x0300015b, 0x03000103, 0x03000105, 0x0300010f, 0x03000120,
                                  0x03000124, 0x03000128, 0x03000107, 0x03000108, 0x03000155};
constexpr uint32_t kStageProperty = 0x0300010a;
constexpr uint32_t kNoOutputProperty = 0x0300016a;
// iris_ctrls.c:562-570 and iris_utils.c:12-23 use the coded input format.
inline uint32_t decoderStage(uint32_t width, uint32_t height)
{
  const uint32_t macroblocks = ((width + 15) / 16) * ((height + 15) / 16);
  return macroblocks < 80 * 45 && width < 1280 && height < 1280 ? 1 : 2;
}
constexpr uint32_t kHevcTier = 0x03000109;
// The AV1-only input-config properties (iris_hfi_gen2.c sm8550_vdec_input_config_param_av1):
// film grain and super block are volatile firmware caps the host re-sends on every
// SETTINGS_CHANGE; the output-port subscribe adds the two WORST_* properties.
constexpr uint32_t kAv1FilmGrain = 0x03000180, kAv1SuperBlock = 0x03000181;
constexpr uint32_t kAv1WorstCompression = 0x03000174, kAv1WorstComplexity = 0x03000175;
// The two AV1 input-port caps both references write before START with iris_set_u32 (U32 payload, value 0): DRAP
// (HFI_PROP_AV1_DRAP_CONFIG, sizes the persist buffer only when set) and ENH_LAYER_COUNT (HFI_PROP_AV1_OP_POINT): Linux
// iris_hfi_gen2.c inst_fw_cap_sm8550_dec DRAP/ENH_LAYER_COUNT, the reference port's QcomIris IrisSession.c caps table.
constexpr uint32_t kAv1DrapConfig = 0x03000189, kAv1OpPoint = 0x03000182;
constexpr uint32_t kComvBufferCount = 0x03000193; // sent before every COMV queue (scratch())
struct Psc {
  uint32_t resolution = 0x014000f0, crop[2] = {0, 0}, depth = 0x00080008, coded = 1, n = 4, poc = 0, profile = 4, level = 18,
           color = 0x14000003, tier = 0, filmGrain = 0, superBlock = 0;
  uint32_t returned = 0;
  uint32_t value(unsigned i) const
  {
    return i == 1   ? resolution
           : i == 2 ? crop[0]
           : i == 3 ? depth
           : i == 4 ? coded
           : i == 5 ? n
           : i == 6 ? poc
           : i == 7 ? profile
           : i == 8 ? level
           : i == 9 ? color
           : i == 10 ? tier
                    : 0;
  }
  // The SETTINGS_CHANGE replay's fail-closed rule: the volatile caps may move,
  // the geometry (resolution, crop, depth, count) may not.
  bool sameGeometry(const Psc &p) const {
    return resolution == p.resolution && crop[0] == p.crop[0] && crop[1] == p.crop[1] &&
      depth == p.depth && n == p.n;
  }
  bool supported() const
  {
    // Returned values must agree with the fixture. Seeded optional fields remain explicitly identified in the log.
    return resolution == 0x014000f0 && !crop[0] && !crop[1] && depth == 0x00080008 && coded == 1 && n && n <= kMaxN &&
           (!(returned & (1u << 6)) || poc == 2) && (!(returned & (1u << 7)) || profile <= 1) && (!(returned & (1u << 8)) || level == 4);
  }
};
enum Stage : unsigned {
  Prepared = 0,
  Opening = 1,
  Config = 2,
  Input = 3,
  FirstPsc = 4,
  Reconfigure = 5,
  Output = 6,
  Draining = 7,
  StopRaw = 8,
  StopInput = 9,
  Closing = 10,
  Finished = 11
};
struct Result {
  int error = 0, close = 0;
  unsigned stage = 0, failedStage = 0, psc = 0, etb = 0, ebd = 0, decoded = 0, corrupt = 0, releases = 0, rawReturns = 0;
  uint32_t rawIndex = ~0u, rawBytes = 0;
  uint32_t errorType = 0, errorFlags = 0, errorPort = 0, errorId = 0, errorHeader = 0;
  bool drainAck = false, last = false, stopRaw = false, stopInput = false, closed = false;
};
struct Observation {
  Result r;
  Psc psc;
  stream::Ledger ledger;
  uint32_t sid=0,flags=0,outputCount=0,queued=0,releasing=0,readonly=0;
  uint64_t token=0,deadline=0;
  int closeRc=0,teardownRc=0;
  bool dmaHeld=false;
  template<class Log> void print(Log &l,const char *which) const {
    l.note("V6f session %s sid %08x phase %u failed %u error %d flags %08x token %llu deadline %llu ETB %u EBD %u PSC %u decoded %u",
      which,sid,r.stage,r.failedStage,r.error,flags,(unsigned long long)token,(unsigned long long)deadline,r.etb,r.ebd,r.psc,r.decoded);
    l.note("V6f state %s close-rc %d teardown %d dma-held %u STOP %u/%u CLOSE %u ACK %u LAST %u queued %u releasing %u readonly %u outputs %u",
      which,closeRc,teardownRc,unsigned(dmaHeld),unsigned(r.stopRaw),unsigned(r.stopInput),unsigned(r.closed),unsigned(r.drainAck),unsigned(r.last),queued,releasing,readonly,outputCount);
    l.note("V6f PSC %s returned %08x res %08x crop %08x/%08x depth %08x coded %u N %u POC %u profile %u level %u color %08x",
      which,psc.returned,psc.resolution,psc.crop[0],psc.crop[1],psc.depth,psc.coded,psc.n,psc.poc,psc.profile,psc.level,psc.color);
    l.note("V6f ledger %s pending %u accepted %llu retired %u cancelled %u high-water %u draining %u paused %u stopped %u",
      which,ledger.pending,(unsigned long long)ledger.accepted,ledger.retired,ledger.cancelled,ledger.highWater,unsigned(ledger.draining),unsigned(ledger.paused),unsigned(ledger.stopped));
    for(unsigned i=0;i<stream::Inputs;++i)l.note("V6f input %s index %u owned %u token %llu uses %u",which,i,unsigned(ledger.inputOwned[i]),(unsigned long long)ledger.inputToken[i],ledger.inputUses[i]);
    for(unsigned i=0;i<stream::Credits;++i) {
      const auto &f=ledger.frames[i];
      l.note("V6f frame %s index %u phase %u token %llu serial %llu flags %08x",which,i,unsigned(f.phase),(unsigned long long)f.token,(unsigned long long)f.serial,f.flags);
    }
    unsigned held=0;for(unsigned i=0;i<stream::Raws;++i)if(ledger.rawHeld[i]) {
      ++held;l.note("V6f RAW %s index %u token %llu uses %u",which,i,(unsigned long long)ledger.rawToken[i],ledger.rawUses[i]);
    }
    l.note("V6f RAW %s held %u",which,held);
  }
};
template<class Log> void printTimeoutObservation(Log &log,const diagnostic::Hardware &hardware,
    const Observation &previous,const Observation &current,const diagnostic::History &history) {
  log.note("V6f snapshot begin version 1 error %d sid %08x before-cleanup 1",current.r.error,current.sid);
  hardware.print(log);previous.print(log,"previous");current.print(log,"current");
  history.commands.print(log,"TX");history.messages.print(log,"RX");
  log.note("V6f snapshot end sid %08x before-cleanup 1",current.sid);
}
// Session has no resource destructor: only the V3 PAS/detach/TLB owner can free the arena.
// Every RX is validated before a four-pass error/info/property/command dispatch. Single worker, no callback re-entry.
template <class Owner> class SelfTest
{
public:
  Owner &o;
  Layout &layout;
  Result r;
  Psc psc;
  bool openSent = false, inputStarted = false, rawStarted = false, drainSent = false, closeSent = false, cleanup = false;
  bool failClosedCleanup = false;
  // Direct output (VideoDirect.h): no RAW buffer is queued at output START or after a release. The consumer arms exactly
  // one RAW slot per submitted picture (armOutput), so the picture can only come back in that slot.
  bool directOutput = false;
  // OPEN, first PSC and at most one retry. With Linux flags a reply may
  // arrive after the next write, so retain both original packet identities.
  struct StageWrite { uint32_t id; bool answered; };
  StageWrite stageWrites[3] = {};
  unsigned stageCount = 0, retryIndex = 0;
  bool stageFallback = false, stageRetryNeeded = false;

  uint32_t stopPending = 0, picture = 0, errorSerial = 0, payloadlessSkipped = 0;
  unsigned stopsRefused = 0;   // fail-closed STOPs the firmware answered with a refusal; CLOSE followed (shutdown)
  bool frameError = false;
  uint64_t deadline = 0;
  uint32_t sessionId = kSessionId;
  uint64_t token = kTimestamp;
  const uint8_t *accessUnit = nullptr;
  uint32_t accessUnitBytes = 0;
  stream::Visibility firstVisibility = stream::Visibility::Unknown;
  bool streaming = false;
  // The original single-picture ladder verifies a sentinel and dumps packets.
  // Keep setup, teardown and fault receipts. Binary per-packet capture during
  // normal streaming is part of verbose diagnostics.
  bool tracePacketHistory() const { return !rawStarted || startingOutput || cleanup || frameLogging(); }
  bool startingOutput = false;
  bool qualificationTrace() const { return !streaming || (!layout.general && frameLogging()); }
  uint32_t expectedPoc = 2, expectedProfile = 0, expectedLevel = 4;
  uint32_t expectedDepth = 8, expectedTier = 0;
  uint32_t activeWidth = 320, activeHeight = 240;
  Psc initialPsc;
  Psc activeAv1Psc;
  unsigned pscCount() const { return layout.hevc || layout.av1 ? 11 : 10; }   // 11: HEVC and AV1 send TIER (field 10)
  // VP9 omits CODED_FRAMES (4), POC (6), SIGNAL_COLOR_INFO (9) and the HEVC TIER (10):
  // its input-config is exactly the seven generic properties. AV1 keeps CODED_FRAMES and
  // POC omitted and adds TIER (main tier 0) and SIGNAL_COLOR_INFO, plus the two AV1-only
  // properties sent after the loop (film grain, super block).
  bool pscField(unsigned i) const {
    return layout.av1 ? (i != 4 && i != 6) : layout.vp9 ? (i != 4 && i != 6 && i != 9 && i != 10)
                                                      : !layout.hevc || (i != 4 && i != 6);
  }
  uint32_t pscId(unsigned i) const { return i == 10 ? kHevcTier : kPscIds[i]; }
  uint32_t rawStride() const { return layout.av1 ? layout.av1Geometry.stride : layout.vp9 ? layout.vp9Geometry.stride : layout.hevc ? layout.hevcGeometry.stride : layout.general ? layout.geometry.stride : 384; }
  uint32_t rawScanlines() const { return layout.av1 ? layout.av1Geometry.scanlines : layout.vp9 ? layout.vp9Geometry.scanlines : layout.hevc ? layout.hevcGeometry.scanlines : layout.general ? layout.geometry.scanlines : 256; }
  uint32_t rawPixelStride() const { return rawStride() / (expectedDepth == 10 ? 2 : 1); }
  unsigned copyRawCount() const {
    const unsigned n = psc.n < 2 ? 2 : psc.n;
    return layout.general && n > layout.rawCount ? layout.rawCount : n;
  }
  // An alternate firmware coded/crop representation is allowed only when it
  // describes the same active picture and fits every already reserved buffer.
  bool pscGeometry() const {
    const uint32_t w=psc.resolution>>16,h=psc.resolution&65535;
    const uint32_t left=psc.crop[0]>>16,top=psc.crop[0]&65535,right=psc.crop[1]>>16,bottom=psc.crop[1]&65535;
    if (!w || !h || ((w|h|left|top|right|bottom)&1) || left+right>=w || top+bottom>=h ||
        w-left-right<activeWidth || h-top-bottom<activeHeight) return false;
    // Only AVC may show less than the SPS's picture (a container that crops what the SPS did not); the rows are all there.
    if ((!layout.general || layout.av1 || layout.vp9 || layout.hevc) && (w-left-right!=activeWidth || h-top-bottom!=activeHeight)) return false;
    if (!layout.general) return psc.resolution==0x014000f0 && !psc.crop[0] && !psc.crop[1];
    if ((psc.returned & 0x2a) != 0x2a) return false; // coded resolution, bit depth and firmware minimum are mandatory
    if (layout.av1) {
      Av1Geometry g;
      if (!g.configure(w, h, expectedDepth) || w > layout.av1Geometry.width || h > layout.av1Geometry.height ||
          g.raw > layout.rawBytes() || g.dpb > layout.dpbBytes()) return false;
      for (unsigned i = 0; i < layout.scratchCount(); ++i) {
        const Buffer *scratch = layout.find(layout.scratchBufType(i), 1);
        if (!scratch || g.scratchBytes(i, psc.n) > scratch->capacity) return false;
      }
      return true;
    }
    if (layout.vp9) {
      Vp9Geometry g;
      if (!g.configure(w, h, expectedDepth) || w > layout.vp9Geometry.width || h > layout.vp9Geometry.height ||
          g.raw > layout.rawBytes() || g.dpb > layout.dpbBytes()) return false;
      for (unsigned i = 0; i < layout.scratchCount(); ++i)
        if (g.scratchBytes(i, psc.n) > layout.scratchSize(i, psc.n)) return false;
      return true;
    }
    if (layout.hevc) {
      HevcGeometry g;
      if (!g.configure(w,h,expectedDepth) || w>layout.hevcGeometry.width || h>layout.hevcGeometry.height ||
          g.raw>layout.rawBytes() || g.dpb>layout.dpbBytes()) return false;
      for(unsigned i=0;i<layout.scratchCount();++i)if(g.scratchBytes(i,psc.n)>layout.scratchSize(i,psc.n))return false;
      return true;
    }
    AvcGeometry g;
    if (!g.configure(w,h) || w>layout.geometry.width || h>layout.geometry.height ||
        g.raw>layout.rawBytes() || g.dpb>layout.dpbBytes()) return false;
    for(unsigned i=0;i<layout.scratchCount();++i)if(g.scratchBytes(i,psc.n)>layout.scratchSize(i,psc.n))return false;
    return true;
  }
  bool adoptPscGeometry() {
    if (!layout.general) return true;
    if (layout.av1) {
      Av1Geometry g;
      if (!g.configure(psc.resolution >> 16, psc.resolution & 65535, expectedDepth)) return false;
      // Layout offsets and capacities stay fixed. Scratch payloads are sized when queued.
      for (unsigned i = 0; i < layout.used; ++i) {
        auto &b = layout.buf[i]; const uint32_t size = b.type == Raw ? g.raw : b.type == Dpb ? g.dpb : b.size;
        if (size > b.capacity) return false;
      }
      layout.av1Geometry = g;
      for (unsigned i = 0; i < layout.used; ++i) {
        auto &b = layout.buf[i]; if (b.type == Raw) b.size = g.raw; else if (b.type == Dpb) b.size = g.dpb;
      }
      if (qualificationTrace()) o.hw.note("V9 AV1 PSC active %ux%u coded %ux%u crop %08x/%08x depth %u byte-stride %u pixel-stride %u scanlines %u UV %u RAW %u DPB %u N %u cap %u returned %08x",
        activeWidth, activeHeight, g.width, g.height, psc.crop[0], psc.crop[1], expectedDepth, g.stride, rawPixelStride(), g.scanlines,
        g.uvOffset, g.raw, g.dpb, psc.n, layout.maxN(), psc.returned);
      return true;
    }
    if (layout.vp9) {
      Vp9Geometry g;
      if (!g.configure(psc.resolution >> 16, psc.resolution & 65535, expectedDepth)) return false;
      // Layout offsets/capacities stay unchanged. Only payload sizes may shrink.
      for (unsigned i = 0; i < layout.used; ++i) {
        auto &b = layout.buf[i]; const uint32_t size = b.type == Raw ? g.raw : b.type == Dpb ? g.dpb : b.size;
        if (size > b.capacity) return false;
      }
      layout.vp9Geometry = g;
      for (unsigned i = 0; i < layout.used; ++i) {
        auto &b = layout.buf[i]; if (b.type == Raw) b.size = g.raw; else if (b.type == Dpb) b.size = g.dpb;
      }
      if (qualificationTrace()) o.hw.note("V9f VP9 PSC active %ux%u coded %ux%u crop %08x/%08x depth %u byte-stride %u pixel-stride %u scanlines %u UV %u RAW %u DPB %u N %u cap %u returned %08x",
        activeWidth, activeHeight, g.width, g.height, psc.crop[0], psc.crop[1], expectedDepth, g.stride, rawPixelStride(), g.scanlines,
        g.uvOffset, g.raw, g.dpb, psc.n, layout.maxN(), psc.returned);
      return true;
    }
    if (layout.hevc) {
      HevcGeometry g;if(!g.configure(psc.resolution>>16,psc.resolution&65535,expectedDepth))return false;
      for(unsigned i=0;i<layout.used;++i) {
        auto &b=layout.buf[i];const uint32_t size=b.type==Raw?g.raw:b.type==Dpb?g.dpb:b.size;
        if(size>b.capacity)return false;
      }
      layout.hevcGeometry=g;
      for(unsigned i=0;i<layout.used;++i) {
        auto &b=layout.buf[i];if(b.type==Raw)b.size=g.raw;else if(b.type==Dpb)b.size=g.dpb;
      }
      if (qualificationTrace()) o.hw.note("V9 HEVC PSC active %ux%u coded %ux%u crop %08x/%08x depth %u byte-stride %u pixel-stride %u scanlines %u UV %u RAW %u DPB %u N %u cap %u returned %08x",
        activeWidth,activeHeight,g.width,g.height,psc.crop[0],psc.crop[1],expectedDepth,g.stride,rawPixelStride(),g.scanlines,g.uvOffset,g.raw,g.dpb,psc.n,layout.maxN(),psc.returned);
      return true;
    }
    AvcGeometry g;if(!g.configure(psc.resolution>>16,psc.resolution&65535))return false;
    // Layout offsets/capacities stay unchanged. Only payload sizes may shrink.
    for(unsigned i=0;i<layout.used;++i) {
      auto &b=layout.buf[i];uint32_t size=b.type==Raw?g.raw:b.type==Dpb?g.dpb:b.size;
      if(size>b.capacity)return false;
    }
    layout.geometry=g;
    for(unsigned i=0;i<layout.used;++i) {
      auto &b=layout.buf[i];if(b.type==Raw)b.size=g.raw;else if(b.type==Dpb)b.size=g.dpb;
    }
    if (qualificationTrace()) o.hw.note("V8 PSC geometry active %ux%u coded %ux%u crop %08x/%08x stride %u scanlines %u UV %u RAW %u DPB %u N %u cap %u",
      activeWidth,activeHeight,g.width,g.height,psc.crop[0],psc.crop[1],g.stride,g.scanlines,g.uvOffset,g.raw,g.dpb,psc.n,layout.maxN());
    return true;
  }
  stream::Ledger ledger;
  timing::Submission submission;
  uint64_t previousSubmitUs = 0, inputSubmitUs[stream::Inputs] = {};
  bool havePreviousSubmit = false;
  // A popped frame is a completion the consumer must retire (releaseOutput). index == ~0u marks an
  // attributed corrupt drop: a no-output completion with no RAW loan behind it (the firmware never
  // returned the picture), so the consumer only emits the NULL-image callback and retires its ledger.
  struct OutputFrame { uint64_t token = 0; unsigned index = 0; uint32_t bytes = 0; uint64_t fbdUs = 0; };
  OutputFrame outputs[stream::Credits] = {};
  unsigned outputHead = 0, outputCount = 0;
  bool publishOutput(uint64_t t, unsigned index, uint32_t bytes) {
    if (outputCount == stream::Credits) return false;
    uint64_t fbdUs = 0;
    if (submission.histogram && index < stream::Raws) {
      fbdUs = o.hw.nowUs();
      submission.histogram->add(timing::SubmitFbd, ledger.find(t)->submittedUs, fbdUs);
    }
    outputs[(outputHead + outputCount) % stream::Credits] = {t, index, bytes, fbdUs};
    ++outputCount;
    return true;
  }
  // 0x06 per-picture corrupt info (0x06000001/2/4) with no FBD in its packet drops the picture the
  // upstream way and leaves one completion owed. The info packet carries no token, so the drop is
  // attributed only when exactly one Submitted AU could own it; the identity of the last owed event
  // is kept for the fail-closed path (nothing in flight) and the drop log.
  unsigned corruptOwed = 0, returnedHead = 0, returnedCount = 0;
  bool batchNoOutput = false, picturePresent = false;
  uint32_t corruptType = 0, corruptFlags = 0, corruptPort = 0, corruptId = 0, corruptHeader = 0;
  uint64_t returnedTokens[stream::Credits] = {};
  void noteRetired(uint64_t t) {
    returnedTokens[returnedHead] = t;
    returnedHead = (returnedHead + 1) % stream::Credits;
    if (returnedCount < stream::Credits) ++returnedCount;
  }
  bool wasRetired(uint64_t t) const {
    for (unsigned i = 0; i < returnedCount; ++i) if (returnedTokens[i] == t) return true;
    return false;
  }
  CompletionTrace *completionTrace = nullptr;
  diagnostic::History *history = nullptr; // storage belongs to the native owner, never the kernel stack
  void (*timeoutObserver)(void *, const SelfTest &) = nullptr;
  void *observerContext = nullptr;
  // A shared-core dispatcher (ResponseDispatcher, below) may hand this session a packet another worker read, and lets a
  // worker that read another session's packet consume it there without treating its session id as a protocol error.
  int (*routeResponse)(void *, Owner &, const uint32_t *, uint32_t) = nullptr;
  void *routeContext = nullptr;
  // An error a SIBLING's pump routed into this session (ResponseDispatcher::route sets it when the routed packet
  // records r.error here): only such an error ends a non-cleanup wait early. An error this session recorded itself —
  // a rejected stage property, fail() without a return — keeps the original single-session flow: the wait drains the
  // remaining answers until done. Cleared when the wait consumes it.
  bool routedError = false;
  // The arena behind this session's layout. A native session binds its own (SessionArena: one per live session, owned
  // by its NativeOwner); a host peer without one keeps reading its owner's `dma.arena`, the original single view (an owner
  // that has no such member, the core itself, reads none: every transaction on it binds a session arena).
  const SessionArena *backing = nullptr;
  template <class T> static auto peerArena(const T &owner) -> decltype(owner.dma.arena) { return owner.dma.arena; }
  static volatile uint8_t *peerArena(...) { return nullptr; }
  template <class T> static auto peerMixed(const T &owner) -> decltype(owner.dma.mixedArena) { return owner.dma.mixedArena; }
  static bool peerMixed(...) { return false; }
  // The CPU view of one buffer of the session's arena, its first byte (SessionArena::cpu): the bytes an AU goes into, a RAW
  // slot is read back through. Null when nothing of the kind was ever given for this buffer: the caller fails the session.
  volatile uint8_t *sessionCpu(const session::Buffer &b) const
  {
    if (backing) return backing->cpu(b);
    volatile uint8_t *base = peerArena(o);
    return base ? base + b.off : nullptr;
  }
  bool sessionMixedArena() const { return backing ? backing->mixed : peerMixed(o); }
  // The owner of a fault address, as the core (Bringup) can tell it from its live arenas; a peer without the word logs none.
  // A pointer, never the object: a host peer takes the trivial fallback, no non-trivial class through a variadic call.
  explicit SelfTest(Owner &owner, Layout &l) : o(owner), layout(l), generation(coreGeneration(owner)) {}
  // The core generation this session was made in (VideoLifecycle.h). Once that one no longer serves, the queues, the
  // registers and the tables behind `o` are off, held, or a newer session's: every path to them asks here first, and again
  // after each wait, because a wait gives up the core-operation lock.
  uint32_t generation;
  bool coreGone() const { return !coreServes(o, generation); }
  // The one error of a session whose core was stopped under it. The first-error snapshot is not taken: it reads the core.
  int coreStopped(int cause = kErrHfi)
  {
    if (!r.error) {
      ++errorSerial;
      r.error = cause;
      r.failedStage = r.stage;
      o.hw.note("V4 core stopped under session %08x stage %u cause %d", sessionId, r.stage, cause);
    }
    return r.error;
  }
  void writeObservation(Observation &s) const {
    s.r=r;s.psc=psc;s.ledger=ledger;s.sid=sessionId;s.token=token;s.deadline=deadline;s.outputCount=outputCount;
    s.flags=unsigned(openSent)|(unsigned(inputStarted)<<1)|(unsigned(rawStarted)<<2)|(unsigned(drainSent)<<3)|
      (unsigned(closeSent)<<4)|(unsigned(cleanup)<<5);
    s.queued=s.releasing=s.readonly=0;s.closeRc=s.teardownRc=0;s.dmaHeld=false;
    for(unsigned i=0;i<layout.used;++i){const auto &b=layout.buf[i];s.queued+=b.queued;s.releasing+=b.pendingRelease;s.readonly+=b.readonly;}
  }
  Observation observation() const {
    Observation s;
    writeObservation(s);
    return s;
  }
  bool pscSupported() const {
    if (!streaming) return psc.supported();
    // Firmware owns profile, tier, level and POC. Require the properties
    // that determine how much storage it will write and its pixel layout.
    if (layout.general)
      return pscGeometry() && psc.n && psc.n <= layout.maxN() &&
        psc.depth == ((expectedDepth << 16) | expectedDepth) &&
        (!(psc.returned & (1u << 4)) || psc.coded == 1);
    // Legacy fixed qualification fixture.
    // 0/1 are Baseline and Constrained Baseline, 4/17 High and Constrained High: names of one stream, by its constraint bits.
    return pscGeometry() && psc.depth == 0x00080008 && psc.coded == 1 &&
      psc.n && psc.n <= layout.maxN() && (!(psc.returned & (1u << 6)) || psc.poc == expectedPoc) &&
      (!(psc.returned & (1u << 7)) || (expectedProfile == 0 ? psc.profile <= 1 : psc.profile == expectedProfile || (expectedProfile == 4 && psc.profile == 17))) && (!(psc.returned & (1u << 8)) || psc.level == expectedLevel);
  }
  // The first AU may arrive after metadata-only input preparation. It cannot
  // change an opened session's identity or replace already submitted input.
  bool nativeInput(uint32_t sid, const uint8_t *bytes, uint32_t size, uint64_t callerToken,
                   stream::Visibility visibility = stream::Visibility::Unknown)
  {
    if (r.error || cleanup || r.etb || !sid || !bytes || !size || size > layout.inputBytes() || size > vtcontract::auCapBytes() ||
        (openSent && (sid != sessionId || !inputStarted || r.stage != Input))) return false;
    sessionId = sid; token = callerToken; accessUnit = bytes; accessUnitBytes = size;
    firstVisibility = visibility;
    return true;
  }
  void stage(Stage s)
  {
    r.stage = s;
    o.hw.stage(60 + int(s), "V4 single-frame transaction");
    if (qualificationTrace()) o.hw.note("V4 phase %u", unsigned(s));
  }
  int fail(int code, uint32_t type = 0, uint32_t flags = 0, uint32_t port = 0, uint32_t id = 0, uint32_t header = 0)
  {
    ++errorSerial;
    // A transport or core fault takes precedence over a session-local refusal.
    if (!r.error || (r.error == kErrStageRejected && code != kErrStageRejected)) {
      r.error = code;
      r.failedStage = r.stage;
      r.errorType = type;
      r.errorFlags = flags;
      r.errorPort = port;
      r.errorId = id;
      r.errorHeader = header;
      if(code==kErrHfiTimeout && streaming && !cleanup && timeoutObserver)
        timeoutObserver(observerContext,*this);
      o.hw.note("V4 first-error %d stage %u session %08x header %u type %08x flags %08x port %u packet %u", code, r.stage, sessionId,
                header, type, flags, port, id);
    }
    return code;
  }
  int tx(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const uint32_t *data = nullptr, unsigned words = 0,
         bool systemOpen = false)
  {
    if (coreGone()) return coreStopped();
    if (words > hfi::kBufferWords - 16 || o.ids.header == 0xffffffffu || o.ids.packet == 0xffffffffu)
      return fail(kErrHfi);
    hfi::begin(o.tx, systemOpen ? 0 : sessionId, o.ids);
    hfi::add(o.tx, type, flags, payload, data, words, o.ids, port);
    if (qualificationTrace())
      o.hw.note("V4 TX stage %u session %08x header %u packet %u type %08x port %u flags %08x payload %u words %u", r.stage, o.tx[1], o.tx[2],
              o.tx[13], type, port, flags, payload, words);
    if(streaming&&history&&tracePacketHistory())history->commands.add(o.tx,o.tx[0],o.hw.nowUs());
    const int rc = o.send(o.tx[0], "V4-session");
    return rc ? fail(rc, type, flags, port) : 0;
  }
  int property(uint32_t id, uint32_t value, uint32_t port, uint32_t payload = 1)
  {
    if (qualificationTrace()) o.hw.note("V4 property %08x port %u payload %u value %08x", id, port, payload, value);
    return tx(id, 0, port, payload, &value, 1);
  }
  int sendStage(uint32_t value, bool confirm)
  {
    if (stageCount == 3) return fail(kErrHfi);
    stageWrites[stageCount++] = {o.ids.packet, false};
    return tx(kStageProperty, confirm ? kHfiHostResponse | kHfiHostIntr : 0, 0, 1, &value, 1);
  }
  bool retryAwaitingReply() const
  {
    return stageFallback && !stageWrites[retryIndex].answered;
  }
  int setDecoderStage()
  {
    uint32_t width = psc.resolution >> 16, height = psc.resolution & 0xffff;
    // These codecs reserve 32-aligned backing here. Linux aligns their source
    // format to 16 at S_FMT and takes the firmware dimensions verbatim at PSC.
    if (r.stage == Config && (layout.vp9 || layout.av1)) {
      width = (activeWidth + 15) & ~15u;
      height = (activeHeight + 15) & ~15u;
    }
    const uint32_t stage = stageFallback ? 1 : decoderStage(width, height);
    if (qualificationTrace()) o.hw.note("decoder STAGE session %08x phase %u coded %ux%u value %u",
              sessionId, r.stage, width, height, stage);
    const bool confirm = stage == 2 || stageFallback;
    const unsigned index = stageCount;
    if (sendStage(stage, confirm)) return r.error;
    if (confirm) {
      if (wait([this, index] { return stageWrites[index].answered; })) return r.error;
      const unsigned applied = stageFallback ? 1 : stage;
      if (qualificationTrace()) o.hw.note("decoder STAGE confirmed session %08x phase %u value %u packet %u",
                sessionId, r.stage, applied, stageWrites[stageCount - 1].id);
    }
    return 0;
  }
  int pair(uint32_t id, uint32_t a, uint32_t b, uint32_t port)
  {
    const uint32_t v[2] = {a, b};
    if (qualificationTrace()) o.hw.note("V4 property %08x port %u payload 13 values %08x/%08x", id, port, a, b);
    return tx(id, 0, port, 13, v, 2);
  }
  int subscribe(unsigned port, bool properties)
  {
    uint32_t v[16] = {properties ? 2u : 1u};
    unsigned count = 1;
    bool overflow = false;   // an id past the array end is dropped and fails the call, never written
    auto push = [&](uint32_t id) {
      if (count < sizeof(v) / sizeof(v[0])) v[count++] = id;
      else overflow = true;
    };
    if (properties) {
      push(port == 1 ? kNoOutputProperty : 0x03000162);
      if (port == 2 && layout.av1) {   // AV1 subscribes PICTURE_TYPE and the two WORST_* properties
        push(kAv1WorstCompression);
        push(kAv1WorstComplexity);
      } else if (port == 2 && !layout.vp9)   // VP9 subscribes PICTURE_TYPE only
        push(0x03000121);
    } else {
      for (unsigned i = 0; i < pscCount(); ++i)
        if (pscField(i) && !(layout.av1 && port == 2 && i == 9)) push(pscId(i));
      if (layout.av1) {
        push(kAv1FilmGrain);
        push(kAv1SuperBlock);
        // The capture port uses the order of the Gen2 AV1 change list.
        if (port == 2) push(pscId(9));
      }
    }
    // Fail closed: a future id list longer than the array is refused before anything reaches the ring.
    if (overflow) return kErrArgument;
    return tx(Subscribe, 3, port, 11, v, count);
  }
  int buffer(Buffer &b, bool release = false, uint32_t dataSize = 0, bool surfaceMapped = false)
  {
    if (!b.size || b.size > b.capacity || b.capacity > layout.arenaBytes() || b.off > layout.arenaBytes() - b.capacity || dataSize > b.size ||
        (release ? (!b.queued || b.pendingRelease || b.readonly) :
                   (b.queued || b.pendingRelease || b.readonly || (b.surfaceOnly && !surfaceMapped))))
      return fail(kErrHfi);
    uint32_t v[16] = {b.type, b.index, b.iova(), 0, 0, b.size, 0, dataSize, dataSize ? uint32_t(token) : 0, dataSize ? uint32_t(token >> 32) : 0, release ? 0x201u : 0x200u,
                      0,      0,       0,        0, 0};
    // Update ownership before ringing: RX can only be processed by this worker, after this call returns.
    if (release)
      b.pendingRelease = true;
    else {
      b.queued = true;
      b.released = false;
    }
    if (!streaming || frameLogging())
      o.hw.note("V4 buffer %s type %u index %u port %u size %u capacity %u iova %08x data %u timestamp %u", release ? "RELEASE" : "QUEUE",
              b.type, b.index, b.port, b.size, b.capacity, b.iova(), dataSize, v[8]);
    const bool timedInput = submission.histogram && b.type == Bitstream && dataSize && !release;
    const uint64_t submitUs = timedInput ? o.hw.nowUs() : 0;
    const int rc = tx(Buffers, release ? 3u : 1u, b.port, 5, v, 16);
    if (timedInput && !rc) {
      // EBD owns the input slot. FBD owns the token and can outlive slot reuse.
      inputSubmitUs[b.index] = submitUs;
      ledger.find(token)->submittedUs = submitUs;
      submission.histogram->add(timing::AcceptSubmit, submission.acceptedUs, submitUs);
      if (havePreviousSubmit) submission.histogram->add(timing::SubmitInterval, previousSubmitUs, submitUs);
      previousSubmitUs = submitUs;
      havePreviousSubmit = true;
    }
    if (rc) {
      if (release)
        b.pendingRelease = false;
      else
        b.queued = false;
    }
    return rc;
  }
  bool validate(const uint32_t *b, uint32_t bytes)
  {
    if (!b || bytes < 64 || bytes > kHfiCorePacketBytes || (bytes & 3) || b[0] != bytes || !b[7] || b[7] > (bytes - 32) / 32)
      return false;
    uint32_t at = 32;
    for (unsigned i = 0; i < b[7]; ++i) {
      if (at > bytes || bytes - at < 32)
        return false;
      const uint32_t *p = b + at / 4;
      if (p[0] < 32 || (p[0] & 3) || p[0] > bytes - at || p[4] > 2)
        return false;
      // Minimum payload sizes from HFI's common payload enum; array/blob/string lengths remain bounded by this packet.
      unsigned need = 0;
      switch (p[3]) {
      case 0:
        break;
      case 1:
      case 2:
      case 8:
      case 9:
      case 10:
      case 11:
      case 12:
        need = 4;
        break;
      case 3:
      case 4:
      case 13:
        need = 8;
        break;
      case 5:
        need = p[1] == Buffers ? 64 : 4;
        break;
      case 6:
      case 7:
        need = 1;
        break;
      default:
        return false;
      }
      if (p[0] - 32 < need)
        return false;
      if (p[1] == Buffers && (p[3] != 5 || p[0] < 96))
        return false;
      at += p[0];
    }
    return at == bytes;
  }
  int receive(const uint32_t *b, uint32_t bytes)
  {
    const uint32_t before = errorSerial;
    if (!validate(b, bytes))
      return fail(kErrHfi);
    // System failures remain actionable even when the header is for a session we do not own.
    for (unsigned at = 32; at < bytes; at += b[at / 4]) {
      const uint32_t *p = b + at / 4;
      const bool sessionStage = b[1] && b[1] == sessionId && !r.closed && p[1] == kStageProperty;
      if (((p[2] & kHfiFwSystemError) && !sessionStage) || (p[1] > 0x05000000 && p[1] < 0x05ffffff))
        return fail(systemResponseError(o), p[1], p[2], p[4], p[5], b[2]);
    }
    if (!b[1]) {
      for (unsigned at = 32; at < bytes; at += b[at / 4]) {
        const uint32_t *p = b + at / 4;
        if (p[2] & 4)
          return fail(kErrHfi, p[1], p[2], p[4], p[5], b[2]);
      }
      // No new system transaction is outstanding; errors were handled above. Do not reinterpret session SUCCESS as INIT.
      return 0;
    }
    if (b[1] != sessionId || r.closed)
      return fail(kErrHfi, 0, b[1], 0, 0, b[2]);
    bool hasPsc = false;
    for (unsigned at = 32; at < bytes; at += b[at / 4])
      if (!cleanup && b[at / 4 + 1] == Settings && b[at / 4 + 4] == 1)
        hasPsc = true;
    if (hasPsc) {
      // A running AV1 session owns the SETTINGS_CHANGE replay below; every other
      // second SETTINGS_CHANGE (and any first one outside the FIRST_IPSC stage) fails.
      const bool replay = streaming && layout.av1 && r.psc != 0;
      if ((r.psc && !replay) || (!r.psc && r.stage != FirstPsc))
        return fail(kErrHfi, Settings);
      psc = replay ? activeAv1Psc : streaming ? initialPsc : Psc{};
      if (streaming && !replay) { psc.poc=expectedPoc; psc.profile=expectedProfile; psc.level=expectedLevel; }
    }
    picture = 0;
    picturePresent = false;
    frameError = false;
    batchNoOutput = false;
    // Prefer the firmware's specific error code to the generic command carrying SESSION_ERROR.
    for (unsigned at = 32; at < bytes; at += b[at / 4]) {
      const uint32_t *p = b + at / 4;
      if (p[1] > 0x04000000 && p[1] < 0x04ffffff)
        fail(kErrHfi, p[1], p[2], p[4], p[5], b[2]);
    }
    for (unsigned pass = 0; pass < 4; ++pass)
      for (unsigned at = 32; at < bytes; at += b[at / 4]) {
        const uint32_t *p = b + at / 4;
        const uint32_t type = p[1], flags = p[2], port = p[4];
        if (type == kStageProperty) {
          if (pass != 0) continue;
          unsigned i = 0;
          while (i < stageCount && stageWrites[i].id != p[5]) ++i;
          if (i == stageCount || port || stageWrites[i].answered)
            return fail(kErrHfi, type, flags, port, p[5], b[2]);
          stageWrites[i].answered = true;
          if (flags & (kHfiFwSessionError | kHfiFwSystemError)) {
            if (cleanup) continue; // STOP/CLOSE already fences the rejected configuration
            if (!stageFallback) stageRetryNeeded = true;
            else if (i >= retryIndex) fail(kErrStageRejected, type, flags, port, p[5], b[2]);
          } else if (!(flags & kHfiFwSuccess)) {
            return fail(kErrHfi, type, flags, port, p[5], b[2]);
          }
          // A successful U32 is firmware status. It need not echo the request.
          continue;
        }
        if (pass == 0) {
          if (flags & 4)
            fail(kErrHfi, type, flags, port, p[5], b[2]);
          continue;
        }
        const bool kind = pass == 1   ? (type > 0x06000000 && type < 0x06ffffff)
                          : pass == 2 ? (type > 0x03000000 && type < 0x03ffffff)
                                      : (type > 0x01000000 && type < 0x01ffffff);
        if (!kind)
          continue;
        if (qualificationTrace()) o.hw.note("V4 RX pass %u stage %u session %08x header %u packet %u type %08x port %u flags %08x bytes %u", pass, r.stage, b[1],
                  b[2], p[5], type, port, flags, p[0]);
        if (pass == 1) {
          if (type == 0x06000001 || type == 0x06000002 || type == 0x06000004) {
            frameError = true;
            corruptType = type;
            // Upstream (iris_hfi_gen2_response.c) logs UNSUPPORTED/DATA_CORRUPT/BUFFER_OVERFLOW as per-picture
            // info, marks the frame data_corrupt and keeps decoding; only the single-frame qualification
            // ladder keeps the session-fatal reaction. A FBD in this same packet consumes the flag as a
            // no-output completion; one left standing after the packet owes its picture the drop.
            if (!streaming)
              fail(kErrHfi, type, flags, port, p[5], b[2]);
            else {
              corruptFlags = flags; corruptPort = port; corruptId = p[5]; corruptHeader = b[2];
              o.hw.note("V6 corrupt-info session %08x header %u type %08x flags %08x port %u packet %u per-picture 1",
                        sessionId, b[2], type, flags, port, p[5]);
            }
          }
          if (type == 0x06000006 && !cleanup) {
            if (!drainSent)
              fail(kErrHfi, type);
            else {
              r.last = true;
              if (qualificationTrace()) o.hw.note("V4 drain LAST info");
            }
          }
          if (type == 0x06000007 && !cleanup && !(streaming && layout.av1 && rawStarted))
            fail(kErrHfi, type);
        } else if (pass == 2) {
          if (type == kNoOutputProperty && port == 1) batchNoOutput = true;
          if (flags & 2)
            continue;
          if (p[0] < 36) {
            // hfi_packet = {size, type, flags, payload_info, port, packet_id, reserved[2], payload[]}; a 32-byte packet
            // with payload_info NONE (e.g. NO_OUTPUT) carries no payload, and Linux never errors on it
            // (iris_hfi_gen2_response.c: property/buffer handlers accept HFI_PAYLOAD_NONE). Skip it before any
            // handler below reads p[8]; only a short packet that claims a payload still fails.
            if (p[3])
              fail(kErrHfi, type);
            else if (!payloadlessSkipped++ && qualificationTrace())
              o.hw.note("V4 payload-less notification type %08x port %u skipped (further ones are silent)", type, port);
            continue;
          }
          if (hasPsc && port == 1) {
            for (unsigned i = 1; i < pscCount(); ++i)
              if (pscField(i) && type == pscId(i)) {
                if (i == 2 && p[0] < 40) {
                  fail(kErrHfi, type);
                  break;
                }
                psc.returned |= 1u << i;
                switch (i) {
                case 1:
                  psc.resolution = p[8];
                  break;
                case 2:
                  psc.crop[0] = p[8];
                  psc.crop[1] = p[9];
                  break;
                case 3:
                  psc.depth = p[8];
                  break;
                case 4:
                  psc.coded = p[8];
                  break;
                case 5:
                  psc.n = p[8];
                  break;
                case 6:
                  psc.poc = p[8];
                  break;
                case 7:
                  psc.profile = p[8];
                  break;
                case 8:
                  psc.level = p[8];
                  break;
                case 9:
                  psc.color = p[8];
                  break;
                case 10:
                  psc.tier = p[8];
                  break;
                }
              }
          }
          if (type == 0x03000162 && port == 2) {
            picture = p[8];
            picturePresent = true;
          }
          if (layout.av1 && port == 1 && p[0] >= 36) {
            // The volatile AV1 caps ride the input-config subscription; a SETTINGS_CHANGE packet
            // delivers their new values before the command itself is handled below.
            if (type == kAv1FilmGrain)
              psc.filmGrain = p[8];
            else if (type == kAv1SuperBlock)
              psc.superBlock = p[8];
          }
        } else {
          if (type == Buffers) {
            completion(p, b[2]);
            continue;
          }
          if (r.error && !cleanup)
            continue;
          if (type == Settings) {
            if (cleanup) continue;
            // First HEVC qualification must retain the complete firmware
            // response even when admission rejects it. RX payload0 alone
            // cannot preserve the second crop word or the returned mask.
            const bool supported = port == 1 && pscSupported();
            if (layout.hevc && (!supported || qualificationTrace())) o.hw.note("V9 HEVC PSC observed port %u returned %08x res %08x crop %08x/%08x depth %08x N %u profile %u level %u tier %u expected %u/%u/%u/%u",
              port,psc.returned,psc.resolution,psc.crop[0],psc.crop[1],psc.depth,psc.n,psc.profile,psc.level,psc.tier,
              expectedDepth,expectedProfile,expectedLevel,expectedTier);
            if (!supported) {
              fail(kErrHfi, type, flags, port, p[5], b[2]);
              continue;
            }
            if (r.psc) {
              // A mid-stream SETTINGS_CHANGE on a running AV1 session replays the input
              // configuration, carrying the harvested film-grain/super-block values, then
              // resumes input (the volatile-cap replay of iris_hfi_gen2_command.c). A
              // geometry change inside it is refused fail-closed, as every other codec.
              if (!streaming || !layout.av1 || !activeAv1Psc.sameGeometry(psc)) {
                fail(kErrHfi, type, flags, port, p[5], b[2]);
                continue;
              }
              if (property(0x0300015b, 1, 1))   // DECODE_ORDER_OUTPUT: upstream's replay re-sends it while client-set
                return r.error;
              for (unsigned i = 1; i < pscCount(); ++i) {
                if(!pscField(i))continue;
                if (i == 2) {
                  if (pair(pscId(i), psc.crop[0], psc.crop[1], 1))
                    return r.error;
                } else if (property(pscId(i), psc.value(i), 1, (i == 7 || i == 8 || i == 10) ? 9 : i == 9 ? 10 : 1))
                  return r.error;
              }
              if (property(kAv1FilmGrain, psc.filmGrain, 1, 9) || property(kAv1SuperBlock, psc.superBlock, 1, 9))
                return r.error;
              const uint32_t cause = Settings;
              if (tx(Resume, 3, 1, 1, &cause, 1))
                return r.error;
              activeAv1Psc = psc;
              if (qualificationTrace()) o.hw.note("V9 AV1 SETTINGS_CHANGE replay film-grain %u super-block %u input-config replayed 1 resume 1",
                        psc.filmGrain, psc.superBlock);
              continue;
            }
            if (streaming) {
              expectedPoc = psc.poc;
              expectedProfile = psc.profile;
              expectedLevel = psc.level;
              expectedTier = psc.tier;
            }
            ++r.psc;
            if (layout.av1) activeAv1Psc = psc;
            if (qualificationTrace()) {
              o.hw.note("V4 PSC FIRST_IPSC 1 input-pause 1 returned %08x N %u", psc.returned, psc.n);
              for (unsigned i = 1; i < pscCount(); ++i)
                if(pscField(i))o.hw.note("V4 PSC property %08x value %08x source %s", pscId(i), psc.value(i),
                          (psc.returned & (1u << i)) ? "returned" : "seeded");
              o.hw.note("V4 PSC crop %08x/%08x supported 1", psc.crop[0], psc.crop[1]);
            }
          } else if (type == Drain) {
            if (!drainSent || port != 1 || !(flags & 1))
              fail(kErrHfi, type, flags, port, p[5], b[2]);
            else {
              r.drainAck = true;
              if (qualificationTrace()) o.hw.note("V4 drain ACK success 1");
            }
          } else if (type == Stop) {
            if (stopPending != port || !port || !(flags & 1))
              fail(kErrHfi, type, flags, port, p[5], b[2]);
            else {
              if (port == 2)
                r.stopRaw = true;
              else
                r.stopInput = true;
              stopPending = 0;
              if (qualificationTrace()) o.hw.note("V4 STOP port %u success 1", port);
            }
          } else if (type == Close) {
            if (!closeSent || port || !(flags & 1))
              fail(kErrHfi, type, flags, port, p[5], b[2]);
            else {
              r.closed = true;
              if (qualificationTrace()) o.hw.note("V4 CLOSE success 1 session %08x", sessionId);
            }
          }
          // OPEN/START/RESUME and subscriptions have no mandatory standalone ACK in the reference protocol.
        }
      }
    // A 0x06 corrupt-info event whose packet carried no FBD leaves one picture dropped the upstream way
    // (no FBD will follow it) and one completion owed. The drop is completed by attributeCorrupt once
    // it can be attributed safely; nothing is retired silently here.
    if (frameError && streaming && !cleanup && !r.error)
      ++corruptOwed;
    return errorSerial != before ? r.error : 0;
  }
  stream::Phase completionPhase(uint64_t t)
  {
    const auto *f = ledger.find(t);
    return f ? f->phase : stream::Phase::Free;
  }
  uint8_t completionOwnership(const Buffer *b) const
  {
    if (!b) return 0;
    unsigned state = unsigned(b->queued) | (unsigned(b->pendingRelease) << 1) | (unsigned(b->readonly) << 2);
    if (b->type == Bitstream && b->index < stream::Inputs && ledger.inputOwned[b->index]) state |= 8;
    if (b->type == Raw && b->index < stream::Raws && ledger.rawHeld[b->index]) state |= 16;
    return uint8_t(state);
  }
  void completionError(CompletionEvent &event, const char *reason, int code = kErrHfi)
  {
    event.reason = reason;
    event.verdict = CompletionVerdict::Error;
    event.error = code;
    fail(code, Buffers, event.flags, event.port, event.packet, event.header);
  }
  void completionPayloadError(CompletionEvent &event, const char *reason)
  {
    o.hw.note("V4 completion payload invariant violated session %08x type %u index %u port %u reason %s",
              sessionId, event.type, event.index, event.port, reason);
    completionError(event, reason);
  }
  void completion(const uint32_t *p, uint32_t header)
  {
    CompletionEvent event = CompletionEvent::from(sessionId, header, p, picture, frameError ? corruptType : 0, batchNoOutput);
    event.picturePresent = picturePresent;
    Buffer *b = layout.find(event.type, event.index);
    if (event.type == Bitstream) {
      if (streaming && event.index < stream::Inputs && ledger.inputOwned[event.index])
        event.token = ledger.inputToken[event.index];
      else if (!streaming)
        event.token = token;
    }
    event.before = completionPhase(event.token);
    event.ownedBefore = completionOwnership(b);
    completeBuffer(p + 8, b, event);
    event.after = completionPhase(event.token);
    event.ownedAfter = completionOwnership(b);
    if (completionTrace) completionTrace->add(event, layout.av1);
    if (event.error)
      o.hw.note("V6 completion error %d reason %s session %08x header %u packet %u port %u type %u index %u "
                "token %llu timestamp %llu phase %u/%u owned %02x/%02x",
                event.error, event.reason, sessionId, header, event.packet, event.port, event.type, event.index,
                (unsigned long long)event.token, (unsigned long long)event.timestamp,
                unsigned(event.before), unsigned(event.after), event.ownedBefore, event.ownedAfter);
  }
  void recycleRaw(Buffer &b, CompletionEvent &event, const char *reason)
  {
    event.reason = reason;
    if (b.readonly || r.last) return;
    // A surface-only RAW still has the same wired destination it had when
    // this completion matched its queue entry. The consumer has no loan yet.
    if (const int rc = buffer(b, false, 0, b.surfaceOnly)) return completionError(event, "raw-requeue", rc);
    event.verdict = CompletionVerdict::Requeued;
    progressed();
  }
  void completeBuffer(const uint32_t *v, Buffer *b, CompletionEvent &event)
  {
    if (event.flags & kHfiFwSessionError) return completionError(event, "firmware-session-error");
    if (!b) return completionPayloadError(event, "buffer-unregistered");
    const bool multiPicture = layout.av1 || layout.vp9;
    const bool internal = b->type != Bitstream && b->type != Raw;
    const bool releaseDone = (v[10] & 1) != 0;
    const bool returnsInternalReference = multiPicture && internal && streaming &&
                                          (b->pendingRelease || (b->readonly && releaseDone));
    if (!b->queued && !returnsInternalReference) return completionPayloadError(event, "buffer-not-queued");
    if (b->port != event.port) return completionPayloadError(event, "buffer-port");
    if (v[2] != b->iova() || v[3] || v[4]) return completionPayloadError(event, "buffer-address");

    // Once the completion identifies an owned buffer, it is back even if its contents are rejected.
    b->queued = false;
    b->readonly = (v[10] & 0x10) != 0;
    if (streaming && multiPicture && internal) {
      // Iris detaches the returned internal buffer from its pool. This
      // driver's internal buffers share a mapped arena, so backing remains
      // resident through the CLOSE fence.
      if (b->pendingRelease && !b->readonly) ++r.releases;
      b->pendingRelease = b->readonly && b->pendingRelease;
      b->released = !b->readonly;
      event.reason = b->readonly ? "internal-readonly" : "internal-return";
      return;
    }
    if (b->pendingRelease) {
      if (!(v[10] & 1)) return completionError(event, "release-ack-missing");
      if (b->readonly) return completionError(event, "release-readonly");
      b->pendingRelease = false;
      b->released = true;
      ++r.releases;
      event.reason = "release-done";
      if (qualificationTrace()) o.hw.note("V4 RELEASE_DONE type %u index %u matched-pending 1", b->type, b->index);
      return;
    }
    if (b->type == Bitstream && streaming) {
      if (b->readonly) return completionError(event, "input-readonly");
      if (b->index >= ledger.inputLimit) return completionError(event, "ledger-input-index");
      if (!ledger.ebd(b->index)) return completionError(event, "ledger-input-not-owned");
    }
    if (v[10] & 1) return completionError(event, "release-unsolicited");
    if (v[5] > b->size) return completionPayloadError(event, "buffer-size");
    if (v[6] > v[5]) return completionPayloadError(event, "data-offset");
    if (v[7] > v[5] - v[6]) return completionPayloadError(event, "data-size");
    if (r.error && !cleanup) {
      event.reason = "session-error";
      return;
    }

    if (b->type == Bitstream) {
      if (streaming) {
        ++r.ebd;
        const uint64_t ebdUs = o.hw.nowUs();
        progressed();
        if (submission.histogram) submission.histogram->add(timing::SubmitEbd, inputSubmitUs[b->index], ebdUs);
        if (frameLogging())
          o.hw.note("V6 EBD session %08x index %u token %llu count %u", sessionId, b->index,
                    (unsigned long long)event.token, r.ebd);
        return;
      }
      if (++r.ebd != 1) return completionError(event, "qualification-ebd-count");
      o.hw.note("V4 EBD count %u", r.ebd);
      o.hw.note("V5 native EBD session %08x token %llu owned-input 1 count %u", sessionId,
                (unsigned long long)token, r.ebd);
      return;
    }
    if (internal) {
      if (streaming && !cleanup) return completionError(event, "unexpected-internal-return");
      return;
    }
    ++r.rawReturns;
    if (streaming && (cleanup || r.stopRaw || ledger.paused || (ledger.ack && ledger.last))) {
      event.reason = cleanup || r.stopRaw ? "closing" : "late-after-drain";
      return;
    }
    if (streaming) {
      if (b->index >= stream::Raws) return completionError(event, "ledger-raw-index");
      if (ledger.rawHeld[b->index]) return completionError(event, "ledger-raw-held");
    }
    const bool pscLast = (v[10] & 0x20000000) != 0;
    if (pscLast && !(streaming && layout.av1)) return completionError(event, "psc-last");
    const bool last = (v[10] & 0x10000000) != 0;
    if (last) {
      if (!drainSent) {
        if (streaming && ledger.barrier) return recycleRaw(*b, event, "late-drain-last");
        return completionError(event, "last-without-drain");
      }
      r.last = true;
      if (qualificationTrace()) o.hw.note("V4 drain LAST raw index %u empty %u", b->index, unsigned(!v[7]));
    }
    const bool noShow = (picture & 0x40) != 0;
    const uint64_t returnedToken = event.token;
    if (streaming) {
      const auto *frame = ledger.find(returnedToken);
      if (last && !v[7]) {
        event.reason = "drain-last";
        return;
      }
      if (pscLast && !v[7]) return recycleRaw(*b, event, "psc-last");
      if ((!frame && wasRetired(returnedToken)) ||
          (multiPicture && frame && frame->phase == stream::Phase::Picture)) {
        if (!multiPicture) {
          event.reason = "late-picture-return";
          o.hw.note("V6 late-FBD session %08x token %llu index %u retired-drop 1", sessionId,
                    (unsigned long long)returnedToken, b->index);
          if (b->readonly) return completionError(event, "raw-readonly");
          if (directOutput) return;
        }
        if (frameError) frameError = false;
        return recycleRaw(*b, event, "late-picture-return");
      }
      const auto visibility = frame ? frame->visibility : stream::Visibility::Unknown;
      const bool hiddenOnly = visibility == stream::Visibility::HiddenOnly;
      const bool intermediate = multiPicture && (noShow || (!v[7] && visibility == stream::Visibility::Mixed));
      const bool corrupt = frameError && !intermediate;
      const bool noPixels = noShow || !v[7];
      if (!multiPicture && !corrupt) {
        if (!layout.hevc && noShow) return completionError(event, "picture-noshow");
        // An empty buffer completes its frame, as Linux's does with V4L2_BUF_FLAG_ERROR (iris_hfi_gen2_response.c:393-396): an AVC or
        // HEVC access unit has no other picture to come. One that names no waiting frame only goes back.
        if (!v[7] && !noShow && (!frame || frame->phase != stream::Phase::Submitted)) return recycleRaw(*b, event, "empty-raw");
        if (v[7] && !noShow && !(picture & (layout.hevc ? 0x3f : 15u))) return completionError(event, "picture-type");
      }
      // Linux returns each non-displayable capture slot with a per-buffer error.
      // VT keeps one callback per input. Only a known hidden-only unit needs a NULL callback here.
      if (multiPicture && noPixels && !corrupt && !hiddenOnly) {
        if (frameError) frameError = false;
        return recycleRaw(*b, event, noShow ? "noshow-raw" : "empty-raw");
      }
      if (!rawStarted) return completionError(event, "capture-not-started");
      if (b->readonly) return completionError(event, "raw-readonly");
      if (!noPixels && !corrupt) {
        if (v[6]) return completionError(event, "raw-data-offset");
        if (v[7] < layout.rawBytes()) return completionError(event, "raw-pixel-size");
      }
      if (outputCount == stream::Credits) return completionError(event, "output-queue-full");
      if (const char *reason = ledger.claimPicture(returnedToken, b->index)) return completionError(event, reason);
      if (corrupt) ++r.corrupt;
      else ++r.decoded;
      frameError = false;
      publishOutput(returnedToken, b->index, (noPixels || corrupt) ? 0 : v[7]);
      event.verdict = CompletionVerdict::Delivered;
      event.reason = corrupt ? "corrupt-no-output" : noShow ? "noshow-no-output" : noPixels ? "empty-no-output" : "picture";
      deadline = o.hw.nowUs() + 5000000;
      if (corrupt)
        o.hw.note("V6 corrupt-drop session %08x token %llu index %u picture %08x count %u bundled-FBD 1 no-output 1",
                  sessionId, (unsigned long long)returnedToken, b->index, picture, r.corrupt);
      if (frameLogging())
        o.hw.note("V6 FBD session %08x token %llu index %u picture %u count %u", sessionId,
                  (unsigned long long)returnedToken, b->index, picture, r.decoded);
      return;
    }
    if (!v[7]) {
      if (!last && !cleanup) return completionError(event, "empty-raw");
      event.reason = last ? "drain-last" : "closing";
      return;
    }
    if (cleanup) return;
    if (!rawStarted) return completionError(event, "capture-not-started");
    if (v[6]) return completionError(event, "raw-data-offset");
    if (returnedToken != token) return completionError(event, "qualification-token");
    if (frameError) return completionError(event, "qualification-corrupt");
    if (!(picture & 1) || (picture & 0x40)) return completionError(event, "qualification-picture-type");
    if (++r.decoded != 1) return completionError(event, "qualification-fbd-count");
    o.hw.barrier();
    volatile uint8_t *raw = sessionCpu(*b);
    if (!raw) return completionError(event, "qualification-raw-mapping", kErrNoMemory);
    if (sessionMixedArena())
      o.hw.invalidateFromPoc(const_cast<const uint8_t *>(raw), v[7]);
    char hash[65];
    o.hw.hashActive(raw, hash);
    o.hw.note("V4 active SHA256 %s", hash);
    r.rawIndex = b->index;
    r.rawBytes = v[7];
    o.hw.note("V5 native FBD session %08x token %llu index %u bytes %u active 115200 SHA256 %s", sessionId,
              (unsigned long long)token, b->index, v[7], hash);
    event.verdict = CompletionVerdict::Delivered;
    event.reason = "qualification-picture";
  }
  // Complete one owed corrupt drop once it is safely attributable. The info packet carries no token, so:
  // exactly one Submitted AU owns it (the Aerial pass-tail shape ends every pass with pending==1) — retire
  // it and publish the memory-less no-output completion the consumer retires; several Submitted AUs — a
  // guess could drop a good AU and desync both ledgers, so wait (their FBDs resolve attribution); none —
  // the event is unattributable and fails closed.
  int attributeCorrupt() {
    if (!corruptOwed) return 1;
    const stream::Record *drop = nullptr;
    unsigned submitted = 0;
    for (const auto &f : ledger.frames) {
      if (f.phase != stream::Phase::Submitted) continue;
      ++submitted;
      if (!drop || f.serial < drop->serial) drop = &f;
    }
    if (submitted != 1) return submitted ? 0 : -1;
    if (outputCount == stream::Credits) return 0;   // the consumer is behind: complete on a later pump
    if (!ledger.retire(drop->token)) return -1;
    ++r.corrupt;
    corruptOwed = 0;
    noteRetired(drop->token);
    // The dropped picture never returns its slot. Direct output keeps exactly one RAW queued (the armed
    // slot): consume it so the next armOutput proceeds. A wrongly consumed slot self-heals — its own late
    // FBD re-queues it through the normal completion path.
    if (directOutput)
      for (unsigned i = 0; i < layout.used; ++i) {
        Buffer &slot = layout.buf[i];
        if (slot.type == Raw && slot.queued && !slot.readonly && !slot.pendingRelease) {
          slot.queued = false;
          o.hw.note("V6 corrupt-drop session %08x raw-slot %u consumed-lost 1",sessionId,slot.index);
          break;
        }
      }
    publishOutput(drop->token,~0u,0);
    progressed();
    o.hw.note("V6 corrupt-drop session %08x token %llu no-FBD type %08x flags %08x port %u packet %u count %u attributed-sole 1",
              sessionId,(unsigned long long)drop->token,corruptType,corruptFlags,corruptPort,corruptId,r.corrupt);
    return 1;
  }
  int receiveRouted(const uint32_t *b, uint32_t bytes)
  {
    if (streaming && history && tracePacketHistory()) history->messages.add(b, bytes, o.hw.nowUs());
    const uint32_t before = errorSerial;
    const int rc = receive(b, bytes);
    if (errorSerial != before) routedError = true;
    return rc;
  }
  int pump()
  {
    if (coreGone()) return coreStopped();
    if (const int fault = latchedCoreFault(o)) return fault;
    int rc = 0;
    for (unsigned n = 0; n < 64; ++n) {
      uint32_t bytes = 0;
      const int read = hfi::read(o.mem, hfi::kMsgq, o.rx, sizeof o.rx, &bytes, [this] { o.hw.barrier(); });
      if (read == 1)
        break;
      if (read) {
        fail(kErrHfi);
        rc = kErrHfi;
        break;
      }
      const unsigned seq=++o.rxEvents;
      const bool packetTrace=!streaming || frameLogging();
      if(packetTrace) o.packetTrace("RX",seq,o.rx,bytes);
      // Another live session's packet (by header session id), or one for this session after its CLOSE: the dispatcher
      // routes it to its owner or drops it as stale; only a system error comes back to this worker.
      const bool foreign = routeResponse && o.rx[1] && (o.rx[1] != sessionId || r.closed);
      const bool traced = streaming && history && tracePacketHistory() && !foreign;
      if(traced) history->messages.add(o.rx,bytes,o.hw.nowUs());
      const int routed = foreign ? routeResponse(routeContext, o, o.rx, bytes) : 1;
      const int got = routed == 1 ? receive(o.rx, bytes) : routed;
      if (got) {
        if(!packetTrace) o.packetTrace("RX",seq,o.rx,bytes);
        if(streaming && history && !traced && !foreign) history->messages.add(o.rx,bytes,o.hw.nowUs());
        rc = got;
        if (rc == kErrSysError || failClosedCleanup) return rc;
      }
    }
    o.drainDebug();
    const uint32_t irq = o.ops.rd(kIris + kWrapperIntrStatus);
    ++o.watchdogSamples;
    o.watchdogSeen |= irq & (1u << 3);
    o.watchdogSeen |= vidirq::watchdog(o.hw);   // the ISR's A2H-watchdog sticky (0 on polled Hw models)
    if (o.watchdogSeen) {
      rc = fail(kErrWatchdog);
      if (failClosedCleanup) return rc;
    }
    if (const int fault = pollFault(o, sessionId)) return fail(fault);
    if (streaming) {
      ledger.ack = r.drainAck; ledger.last = r.last;
      // The consumer's own retire (releaseOutput) can be what makes a owed drop attributable; complete it
      // before the idle clear so the retired credit never becomes a 5 s progress timeout.
      if (corruptOwed && !cleanup && !r.error && attributeCorrupt() < 0)
        rc = fail(kErrHfi, corruptType, corruptFlags, corruptPort, corruptId, corruptHeader);
      if (!ledger.pending && !ledger.draining && ledger.inputsEmpty()) deadline = UINT64_MAX;
    }
    if (o.hw.nowUs() >= deadline && !cleanup)
      rc = fail(kErrHfiTimeout);
    if (stageRetryNeeded && !r.error && !rc && !cleanup) {
      stageRetryNeeded = false;
      stageFallback = true;
      retryIndex = stageCount;
      o.hw.note("decoder STAGE rejected session %08x phase %u: retry STAGE_1", sessionId, r.stage);
      return sendStage(1, true);
    }
    return rc;
  }
  template <class Done> int wait(Done done, unsigned ms = 1000)
  {
    const uint64_t until = o.hw.nowUs() + uint64_t(ms) * 1000;
    uint32_t wake = vidirq::gen(o.hw);   // armed before the first pump: a kick during it ends the next wait
    for (;;) {
      const int rc = pump();
      if (coreGone()) return coreStopped();
      if (rc && (!cleanup || failClosedCleanup))
        return rc;
      // A packet another worker read may have recorded this session's error (a routed session-local HFI error): the
      // wake hook ended the wait, and the error ends it here too, not the budget. Only a routed error does: an error
      // this session recorded itself (a rejected stage property, fail() without a return) keeps the original flow —
      // the wait drains the remaining answers until done(), byte-identically to the single-session case.
      if (r.error && !cleanup && routedError) {
        routedError = false;
        return r.error;
      }
      if (failClosedCleanup && r.error) return r.error;
      if (done() && (cleanup || !retryAwaitingReply()))
        return 0;
      const uint64_t nowUs = o.hw.nowUs();
      if (nowUs >= until) {
        vidirq::miss(o.hw);   // the whole budget ran out: one missed interrupt; the Hw's guard may retire the line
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
  int scratch(unsigned set, unsigned n)
  {
    if (!n || n > layout.maxN() || property(0x03000193, n, 1))
      return r.error ? r.error : fail(kErrHfi);
    for (unsigned i = 0; i < layout.scratchCount(); ++i) {
      Buffer &b = *layout.find(layout.scratchBufType(i), set);
      b.size = layout.scratchSize(i, n);
      if(!b.size || b.size>b.capacity)return fail(kErrHfi);
      if (buffer(b))
        return r.error;
    }
    if (qualificationTrace()) o.hw.note("V8 scratch set %u N %u COMV %u count %u general %u",set,n,layout.scratchSize(1,n),layout.scratchCount(),unsigned(layout.general));
    return 0;
  }
  // Format/layout-only control path. No AU, frame credit or output port is
  // submitted here; native StartSession waits for this before reporting ready.
  int prepareInput()
  {
    if (r.error) return r.error;
    if (cleanup || openSent || inputStarted || r.etb) return kErrArgument;
    deadline = o.hw.nowUs() + 5000000;
    stage(Opening);
    const uint32_t sid = sessionId;
    if (tx(Open, 3, 0, 1, &sid, 1, true))
      return r.error;
    openSent = true;
    if (consumed())
      return r.error;
    // // acceptance is established by PSC downstream; this is only submission/consumption
    stage(Config);
    if (property(0x03000100, layout.vp9 ? 5 : layout.av1 ? 7 : layout.hevc ? 3 : 1, 0, 9) || property(0x03000168, 0, 1) ||
        (streaming && property(0x0300015b, 1, 1)))
      return r.error;
    for (unsigned i = 1; i < pscCount(); ++i) {
      if(!pscField(i))continue;
      if (i == 2) {
        if (pair(pscId(i), psc.crop[0], psc.crop[1], 1))
          return r.error;
      } else if (property(pscId(i), psc.value(i), 1, (i == 7 || i == 8 || i == 10) ? 9 : i == 9 ? 10 : 1))
        return r.error;
    }
    if (layout.av1 &&
        (property(kAv1FilmGrain, psc.filmGrain, 1, 9) || property(kAv1SuperBlock, psc.superBlock, 1, 9)))
      return r.error;   // the volatile caps seed 0 (the platform defaults) and ride the SETTINGS_CHANGE replay
    // Before the first SETTINGS_CHANGE, Iris sizes AV1 COMV to the advertised output minimum.
    const unsigned initialComvCount = layout.av1 ? psc.n : 4;
    // AV1: DRAP and OP_POINT follow the RAW-port profile/level, as in the reference's cap order (TIER_AV1, DRAP, ...,
    // ENH_LAYER_COUNT, then HOST_MAX/STAGE/PIPE/RAP). ANALYSIS-video-av1-start-quarantine-1222: reference parity; the
    // firmware's START refusal (00001009) is not yet tied to them.
    if (property(0x03000107, streaming ? expectedProfile : 4, 2, 9) || property(0x03000108, streaming ? expectedLevel : 18, 2, 9) ||
        (layout.av1 && (property(kAv1DrapConfig, 0, 1) || property(kAv1OpPoint, 0, 1))) || property(0x03000169, 1, 1) || property(0x03000123, 64, 1) ||
        setDecoderStage() || property(0x0300010b, 4, 0) || buffer(*layout.find(Persist, 0)) || scratch(0, initialComvCount) ||
        subscribe(1, false) || subscribe(1, true))
      return r.error;
    stage(Input);
    inputStarted = true;
    if (tx(Start, 3, 1, 0) || consumed())
      return r.error;
    deadline = UINT64_MAX; // an idle prepared session is not a missing picture
    return 0;
  }
  // The firmware moved: a running stream has to move again within five seconds. Before its first format report there is no such
  // limit, as in Linux iris: the firmware takes the next inputs, and the client decides how long it goes on.
  void progressed() { deadline = streaming && !rawStarted ? UINT64_MAX : o.hw.nowUs() + 5000000; }
  // The whole start in one call, for a caller with a single access unit: it alone must bring the format.
  int transaction()
  {
    if (const int rc = firstInput()) return rc;
    if (wait([this] { return r.psc == 1; })) return r.error;
    if (const int rc = startOutput()) return rc;
    if (streaming) return 0;
    stage(Draining);
    drainSent = true;
    if (tx(Drain, 7, 1, 0) ||
        wait([this] { return r.decoded == 1 && r.ebd == 1 && r.drainAck && r.last && r.releases == 5; }, 5000))
      return r.error;
    o.hw.note("V4 frame gate PASS ETB %u EBD %u PSC %u decoded %u drain-ack %u LAST %u N %u", r.etb, r.ebd, r.psc, r.decoded,
              unsigned(r.drainAck), unsigned(r.last), psc.n);
    return 0;
  }
  // The first access unit goes in. Its format report comes with a later pump; startOutput follows it.
  int firstInput()
  {
    if (r.error) return r.error;
    if (cleanup || r.etb || rawStarted || !accessUnit || !accessUnitBytes) return kErrArgument;
    if (qualificationTrace()) o.hw.note("V5 transaction caller-input session %08x token %llu bytes %u embedded-fixture 0", sessionId,
              (unsigned long long)token, accessUnitBytes);
    if (!inputStarted) {
      if (const int rc = prepareInput()) return rc;
    } else if (!openSent || r.stage != Input) return kErrArgument;
    deadline = o.hw.nowUs() + 5000000;
    ledger.inputLimit = layout.decoderInputs;
    Buffer &input = *layout.find(Bitstream, 0);
    volatile uint8_t *dst = sessionCpu(input);
    if (!dst) return fail(kErrNoMemory);
    copyToArena(dst, accessUnit, accessUnitBytes);
    if (sessionMixedArena()) o.hw.cleanToPoc(const_cast<const uint8_t *>(dst), accessUnitBytes);
    else o.hw.barrier();
    if (streaming) {
      auto *frame = ledger.accept(token);
      if (!frame || !ledger.submit(token, 0)) return fail(kErrHfi);
      frame->visibility = firstVisibility;
    }
    ++r.etb;
    stage(FirstPsc); // RX may arrive immediately after ETB; the next pump sees this phase
    if (streaming) progressed();
    if (buffer(input, false, accessUnitBytes)) return r.error;
    if (streaming) { accessUnit = nullptr; accessUnitBytes = 0; }   // copied; streamSubmit takes the next ones
    return 0;
  }
  bool formatReported() const { return r.psc && !rawStarted; }
  // iris answers the report the same way: the output side is set up for it, input resumes, the output queue starts.
  int startOutput()
  {
    if (r.error) return r.error;
    if (cleanup || !formatReported()) return kErrArgument;
    startingOutput = true;
    deadline = o.hw.nowUs() + 5000000;
    if (qualificationTrace()) o.hw.note("V4 acceptance OPEN CONFIG START BITSTREAM downstream-PSC 1");
    stage(Reconfigure);
    if (!adoptPscGeometry()) return fail(kErrHfi,Settings);
    if (property(0x03000184, 1, 2) || property(0x03000101, expectedDepth == 10 ? 3 : 1, 2, 9) ||
        pair(0x03000104, (rawPixelStride()<<16)|rawScanlines(), (rawPixelStride()<<16)|((rawScanlines()/2+15)&~15u), 2))
      return r.error;
    for (unsigned i = 0; i < layout.scratchCount(); ++i)
      if (buffer(*layout.find(layout.scratchBufType(i), 0), true))
        return r.error;
    if (scratch(1, psc.n) || setDecoderStage() || property(0x0300010b, 4, 0))
      return r.error;
    const uint32_t cause = Settings;
    if (tx(Resume, 3, 1, 1, &cause, 1) || subscribe(2, false))
      return r.error;
    for (unsigned i = 1; i < pscCount(); ++i) {
      if (!pscField(i) || (layout.av1 && i == 9)) continue;
      if (i == 2) {
        if (pair(pscId(i), psc.crop[0], psc.crop[1], 2))
          return r.error;
      } else if (property(pscId(i), psc.value(i), 2))
        return r.error;
    }
    if (layout.av1 && (property(kAv1FilmGrain, psc.filmGrain, 2) ||
                       property(kAv1SuperBlock, psc.superBlock, 2) ||
                       property(pscId(9), psc.color, 2)))
      return r.error;
    if (subscribe(2, true))
      return r.error;
    stage(Output);
    rawStarted = true;
    if (tx(Start, 3, 2, 0) || consumed())
      return r.error;
    const unsigned count = directOutput ? 0 : copyRawCount();
    const unsigned dpbCount = layout.av1 ? Av1Geometry::MaxN : psc.n;
    for (unsigned i = 0; i < dpbCount; ++i)
      if (buffer(*layout.find(Dpb, i)))
        return r.error;
    for (unsigned i = 0; i < count; ++i) {
      Buffer &b = *layout.find(Raw, i);
      // General native output never checked the diagnostic sentinel. Firmware
      // owns and writes RAW after queueing; do not overwrite it just to discard
      // the check. Preserve the barrier and the exact descriptor/queue order.
      if (streaming && layout.general) { o.hw.barrier(); if (buffer(b)) return r.error; continue; }
      volatile uint8_t *raw = sessionCpu(b);
      if (!raw) return fail(kErrNoMemory);
      for (unsigned j = 0; j < layout.rawBytes(); ++j)
        raw[j] = 0xa5;
      if (sessionMixedArena())
        o.hw.cleanToPoc(const_cast<const uint8_t *>(raw), layout.rawBytes());
      char hash[65];
      if(layout.general){o.hw.barrier();if(buffer(b))return r.error;continue;}
      o.hw.hashActive(raw, hash);
      if (sameText(hash, kGolden))
        return fail(kErrHfi);
      o.hw.note("V4 sentinel RAW index %u active SHA256 %s differs-golden 1", i, hash);
      o.hw.barrier();
      if (buffer(b))
        return r.error;
    }
    startingOutput = false;
    if (streaming && qualificationTrace())
      o.hw.note("V6 persistent OPEN ready session %08x PSC %u N %u decode-order 1 aperture %u entries %u",sessionId,r.psc,psc.n,layout.bytes,layout.used);
    return 0;
  }
  int streamSubmit(const uint8_t *bytes, uint32_t size, uint64_t t,
                   stream::Visibility visibility = stream::Visibility::Unknown) {
    // The boot cap (auCapBytes), not the narrow constant: the c14t clip's second 1394590 B IDR arrived after the
    // finish barrier and died here at stage 70 (-22) while the first went through nativeInput's 7 MiB bound.
    if (!streaming || !r.etb || cleanup || r.error || !bytes || !size || size > layout.inputBytes() || size > vtcontract::auCapBytes()) return -22;
    if (ledger.paused) {
      const uint32_t cause=Drain;
      if(tx(Resume,3,1,1,&cause,1)||tx(Resume,3,2,1,&cause,1)||!ledger.resume())return fail(kErrHfi);
      drainSent=r.drainAck=r.last=false;stage(Output);
      for (unsigned i = 0; !directOutput && i < copyRawCount(); ++i) {
        auto &b = *layout.find(Raw, i);
        if (!b.queued && !b.pendingRelease && !b.readonly && !ledger.rawHeld[i] && buffer(b)) return r.error;
      }
      if (qualificationTrace()) o.hw.note("V6 resume session %08x BITSTREAM RAW cause DRAIN",sessionId);
    }
    if (formatReported()) return 1;   // the firmware paused input with its report: startOutput resumes it
    const int index=ledger.freeInput();
    if(index<0 || ledger.pending==stream::Credits)return 1; // back-pressure, no mutation
    auto *frame = ledger.accept(t);
    if (!frame || !ledger.submit(t, unsigned(index))) return fail(kErrHfi);
    frame->visibility = visibility;
    Buffer &b=*layout.find(Bitstream,unsigned(index));
    if(b.queued||b.readonly||b.pendingRelease)return fail(kErrHfi);
    volatile uint8_t *dst=sessionCpu(b);
    if(!dst)return fail(kErrNoMemory);
    copyToArena(dst, bytes, size);
    if (sessionMixedArena()) o.hw.cleanToPoc(const_cast<const uint8_t *>(dst), size);
    else o.hw.barrier();
    token=t;++r.etb;progressed();
    if (frameLogging())
      o.hw.note("V6 ETB session %08x token %llu index %u bytes %u count %u input-reuse %u",sessionId,
              (unsigned long long)t,b.index,size,r.etb,ledger.inputReuse);
    return buffer(b,false,size);
  }
  const OutputFrame *nextOutput() const {
    return outputCount && !cleanup && !r.error ? &outputs[outputHead] : nullptr;
  }
  bool popOutput(OutputFrame &f) {
    const auto *next=nextOutput();
    if(!next)return false;f=*next;outputHead=(outputHead+1)%stream::Credits;--outputCount;return true;
  }
  int releaseOutput(unsigned index,uint64_t t) {
    if(!streaming||!ledger.release(index,t)||!ledger.retire(t))return fail(kErrHfi);
    if (layout.av1 || layout.vp9) noteRetired(t);
    Buffer *b=layout.find(Raw,index);
    if(!b||b->queued||b->readonly||b->pendingRelease)return fail(kErrHfi);
    if (frameLogging())
      o.hw.note("V6 RAW recycle session %08x token %llu index %u raw-reuse %u",sessionId,(unsigned long long)t,index,ledger.rawReuse);
    if (sessionMixedArena() && (r.error || o.rep.fsr || o.watchdogSeen)) return 0;
    if(!directOutput && !cleanup && !r.error && !(r.drainAck&&r.last))return buffer(*b);
    return 0;
  }
  // Direct output: queue the one RAW slot the next picture decodes into. Nothing else may be queued or lent.
  unsigned rawQueued() const {
    unsigned n=0;for(unsigned i=0;i<layout.used;++i)n+=layout.buf[i].type==Raw&&layout.buf[i].queued;return n;
  }
  int armOutput(unsigned index, bool surfaceMapped = false) {
    if(!streaming||!directOutput||!rawStarted||cleanup||r.error)return -22;
    Buffer *b=layout.find(Raw,index);
    if(!b||index>=stream::Raws||b->queued||b->readonly||b->pendingRelease||ledger.rawHeld[index]||rawQueued())return fail(kErrHfi);
    o.hw.barrier();
    return buffer(*b, false, 0, surfaceMapped);
  }
  int beginDrain() {
    if(!streaming||r.error||cleanup)return -22;
    if(ledger.paused||ledger.draining)return 0;
    if(!ledger.beginDrain())return fail(kErrHfi);
    stage(Draining);drainSent=true;r.drainAck=r.last=false;deadline=o.hw.nowUs()+5000000;
    return tx(Drain,7,1,0);
  }
  int drainStatus() {
    if(r.error)return r.error;
    if(ledger.paused)return 1;
    if(!ledger.drainReady())return 0;
    // ACK+LAST fences all prior RAW events. Any accepted picture with no FBD
    // remains explicit no-output; caller retires it via the same completion path.
    return ledger.pending ? 2 : (ledger.drained()?1:0);
  }
  int retireNoOutput(uint64_t t) {
    auto *f=ledger.find(t);
    if(!ledger.drainReady()||!f||f->phase!=stream::Phase::Submitted)return -22;
    // A retired no-output AU still owes its consumer the completion: publish the memory-less record in
    // the same breath, or the drain would retire a ledger entry behind the VT consumer's back.
    if(outputCount==stream::Credits)return -22;
    if(!ledger.retire(t))return -22;
    noteRetired(t);
    publishOutput(t,~0u,0);
    if (frameLogging()) o.hw.note("V6 retire-no-output session %08x token %llu no-output 1",sessionId,(unsigned long long)t);
    return 0;
  }
  // Native prepare/submit also records this session-local error on the owner.
  // Fence DMA with the same confirmed STOP/CLOSE used by a healthy session.
  // A per-session firmware refusal (DESIGN-full-capability.md 5.2, R1): a SETTINGS_CHANGE this session refused (the first one
  // outside its limits, a second one outside the AV1 replay) or a session error packet (0x0400000x). The firmware answered; the
  // session ends, the core does not (Linux iris: that instance goes to its error state, the others run on). Also a refused
  // session COMMAND: a 0x01xxxxxx echo the firmware flagged SESSION_ERROR without SYSTEM_ERROR (a START refused with flags 4,
  // REA-av1-start-refused; Linux handle_session_error fails that instance only). A system error, watchdog or fault is
  // recorded as another code (kErrSysError/kErrWatchdog/kErrFault) and never matches here.
  bool sessionRefusal() const
  {
    const bool sessionFlagged = (r.errorFlags & kHfiFwSessionError) && !(r.errorFlags & kHfiFwSystemError);
    const bool commandRefused = sessionFlagged && r.errorType > 0x01000000u && r.errorType < 0x01ffffffu;
    // A refused session PROPERTY: its echo flagged SESSION_ERROR without SYSTEM_ERROR, with or without a 0x0400000x packet
    // (Linux iris_hfi_gen2_response.c handles SESSION_ERROR on every packet type as that instance's error), e.g. an AV1
    // DRAP_CONFIG/OP_POINT write this firmware does not take (ANALYSIS-video-av1-start-quarantine-1222). The protocol's error
    // scope, not a list of ids. Property writes carry host flags 0, so a local send failure never matches. STAGE keeps its
    // own answered-write handling (retry, kErrStageRejected); a kErrHfi on STAGE is a protocol mismatch and stays fatal.
    const bool propertyRefused = sessionFlagged && r.errorType > 0x03000000u && r.errorType < 0x03ffffffu &&
                                 r.errorType != kStageProperty;
    // A refused BUFFER answer (0x01000009: the firmware's registration check failed for one buffer of this session) is the same
    // session-scoped refusal on a healthy core (REA-vp9-two-session-buffer; Linux fails that instance only), whatever the flags.
    return r.error == kErrHfi && (r.errorType == Settings || r.errorType == Buffers || commandRefused || propertyRefused ||
                                  (r.errorType > 0x04000000u && r.errorType <= 0x0400000fu));
  }
  // The fence close of a session the firmware refused (a rejected stage, or a session refusal above): STOP and CLOSE in their
  // fail-closed form; an unanswered CLOSE fails as before (the caller quarantines). The recorded error is kept for the report.
  int closeRejectedStage()
  {
    if (r.error != kErrStageRejected && !sessionRefusal()) return kErrArgument;
    return fenceClose();
  }
  // The same close for any session-local error on a healthy core (a broken protocol step, a missing answer, no memory): a
  // CLOSE the firmware confirms ends this session's DMA and its siblings go on. Only without one must the core be stopped.
  int fenceClose()
  {
    const int was = r.error;
    // The whole first-error record, not only its code: a STOP refusal the fence close went past (shutdown) records its own
    // type/flags/port while r.error is clear, and the report must still name the refusal that ended the session.
    const unsigned wasStage = r.failedStage;
    const uint32_t wasType = r.errorType, wasFlags = r.errorFlags, wasPort = r.errorPort, wasId = r.errorId,
                   wasHeader = r.errorHeader;
    r.error = 0;
    ledger.cancel();
    const int rc = shutdown(true);
    if (!r.error) {
      r.error = was;
      r.failedStage = wasStage;
      r.errorType = wasType; r.errorFlags = wasFlags; r.errorPort = wasPort; r.errorId = wasId; r.errorHeader = wasHeader;
    }
    return rc;
  }
  int shutdown(bool failClosed = false)
  {
    if (coreGone()) return r.close = coreStopped();
    if (const int fault = latchedCoreFault(o)) return r.close = fault;
    cleanup = true;
    failClosedCleanup = failClosed;
    auto abortCleanup = [this](int error) {
      r.close = error;
      o.hw.note("V9c session cleanup stopped at first error %d no-further-HFI 1",error);
      stage(Finished);
      return error;
    };
    if (failClosed && r.error) return abortCleanup(r.error);
    // Linux iris_session_streamoff (iris_common.c:201-230): a STOP the firmware answers with an error ends in
    // iris_kill_session, which still sends CLOSE. Here, in the fail-closed form: a STOP the firmware ANSWERED with a refusal
    // of that STOP (its echo flagged SESSION_ERROR without SYSTEM_ERROR, or a 0x0400000x session error such as INVALID_STATE
    // for a port whose START it refused: pad2 Step 88 AV1, 2026-12-22) on a core with no fault, watchdog or system error is a
    // firmware answer, not a hung firmware: it is noted and the close goes on to CLOSE, whose answer decides (an unanswered or
    // refused CLOSE still stops the cleanup and the caller quarantines). A STOP left unanswered (timeout), any other error
    // (a buffer or settings answer, a system error), a watchdog or a fault still stops the cleanup here, as before.
    auto stopRefused = [this](unsigned port, int got) {
      const int e = got ? got : r.error;
      const bool refusal = !(r.errorFlags & kHfiFwSystemError) &&
                           ((r.errorType == Stop && (r.errorFlags & kHfiFwSessionError)) ||
                            (r.errorType > 0x04000000u && r.errorType <= 0x0400000fu));
      if (e != kErrHfi || r.error != kErrHfi || !refusal || coreGone() || latchedCoreFault(o)) return false;
      // The pump that read the refusal returned before its watchdog/fault sampling (failClosedCleanup): sample both here,
      // the same reads as pump(), so no CLOSE goes to a core that raised a sign with that answer.
      o.watchdogSeen |= o.ops.rd(kIris + kWrapperIntrStatus) & (1u << 3);
      o.watchdogSeen |= vidirq::watchdog(o.hw);
      if (o.watchdogSeen || o.rep.fsr || pollFault(o, sessionId)) return false;
      ++stopsRefused;
      o.hw.note("V9c session %08x STOP port %u refused type %08x flags %08x port %u on a healthy core: CLOSE follows", sessionId,
                port, r.errorType, r.errorFlags, r.errorPort);
      r.error = 0;
      stopPending = 0;
      return true;
    };
    int rc = 0;
    if (rawStarted) {
      stage(StopRaw);
      stopPending = 2;
      int got = tx(Stop, 7, 2, 0);
      if (!got)
        got = wait([this] { return r.stopRaw; });
      if (failClosed && (got || r.error)) {
        if (!stopRefused(2, got)) return abortCleanup(got ? got : r.error);
        got = 0;
      }
      if (got && !rc)
        rc = got;
    }
    if (inputStarted) {
      stage(StopInput);
      stopPending = 1;
      int got = tx(Stop, 7, 1, 0);
      if (!got)
        got = wait([this] { return r.stopInput; });
      if (failClosed && (got || r.error)) {
        if (!stopRefused(1, got)) return abortCleanup(got ? got : r.error);
        got = 0;
      }
      if (got && !rc)
        rc = got;
    }
    if (openSent) {
      stage(Closing);
      closeSent = true;
      int got = tx(Close, 7, 0, 0);
      if (!got)
        got = wait([this] { return r.closed; });
      if (got && !rc)
        rc = got;
      if (failClosed && (got || r.error)) return abortCleanup(got ? got : r.error);
    }
    // A bounded extra pump detects already queued late replies while backing
    // remains owned by the core.
    const int late = pump();
    if (late && !rc)
      rc = late;
    r.close = rc;
    const bool released = failClosed && !rc && r.closed;
    if (released && streaming) {
      ledger.closed();
      outputHead = outputCount = 0;
      corruptOwed = returnedHead = returnedCount = 0;
    }
    unsigned queued = 0, refs = 0, pending = 0;
    for (unsigned i = 0; i < layout.used; ++i) {
      Buffer &b = layout.buf[i];
      queued += b.queued;
      refs += b.readonly;
      pending += b.pendingRelease;
      if ((b.queued || b.readonly || b.pendingRelease) && (qualificationTrace() || r.error || !r.closed || r.close))
        o.hw.note("V4 ledger type %u index %u iova %08x queued %u readonly %u pending-release %u %s", b.type, b.index,
                  b.iova(), unsigned(b.queued), unsigned(b.readonly), unsigned(b.pendingRelease),
                  released ? "released-on-close 1" : "retained-until-PAS 1");
      if (released) b.queued = b.readonly = b.pendingRelease = false;
    }
    if (qualificationTrace() || r.error || !r.closed || r.close) o.hw.note("V4 session end closed %u close-error %d queued %u readonly %u pending %u arena-retained 1", unsigned(r.closed), r.close,
              queued, refs, pending);
    stage(Finished);
    return rc;
  }
  int run()
  {
    const int rc = transaction();
    // Preserve all fields even when validation rejected PSC or an earlier stage failed (returned=0 means defaults).
    o.hw.note("V4 PSC-raw resolution %08x crop %08x/%08x depth %08x coded %08x N %u POC %u profile %u level %u color %08x returned %08x",
              psc.resolution, psc.crop[0], psc.crop[1], psc.depth, psc.coded, psc.n, psc.poc, psc.profile, psc.level, psc.color,
              psc.returned);
    shutdown();
    return rc ? rc : r.error ? r.error : r.close;
  }
};

// All native transactions share one message queue. Dispatch foreign responses by session id under the core-op lock.
// The destination owns its session errors. System errors also reach the reader, and detached ids count as stale.
template <class Owner> class ResponseDispatcher {
  struct Destination {
    void *tx = nullptr;
    const uint32_t *id = nullptr;
    const bool *closed = nullptr;
    uint32_t generation = 0;
    int (*receive)(void *, const uint32_t *, uint32_t) = nullptr;
  } slots[stream::kMaxNativeSessions] = {};
  static int route(void *context, Owner &core, const uint32_t *b, uint32_t bytes) {
    auto &d = *static_cast<ResponseDispatcher *>(context);
    if (!b || bytes < 8 || !b[1]) return 1;
    for (const auto &slot : d.slots) {
      if (!slot.tx || *slot.id != b[1] || *slot.closed || !coreServes(core, slot.generation)) continue;
      const int rc = slot.receive(slot.tx, b, bytes);
      if (d.wake) d.wake(d.wakeContext);
      return rc == kErrSysError ? rc : 0;
    }
    // A malformed packet or a system failure for an unknown or closed id still belongs to the reader.
    if (!responseFramed(b, bytes)) return 1;
    for (unsigned at = 32; at < bytes; at += b[at / 4]) {
      const uint32_t *p = b + at / 4;
      if ((p[2] & kHfiFwSystemError) || (p[1] > 0x05000000 && p[1] < 0x05ffffff)) return 1;
    }
    if (d.completionTrace) {
      uint32_t picture = 0, corrupt = 0;
      bool noOutput = false, picturePresent = false;
      for (unsigned at = 32; at < bytes; at += b[at / 4]) {
        const uint32_t *p = b + at / 4;
        if (p[1] == 0x03000162 && p[4] == 2 && p[0] >= 36) {
          picture = p[8];
          picturePresent = true;
        }
        if (p[1] == kNoOutputProperty && p[4] == 1) noOutput = true;
        if (p[1] == 0x06000001 || p[1] == 0x06000002 || p[1] == 0x06000004) corrupt = p[1];
      }
      for (unsigned at = 32; at < bytes; at += b[at / 4]) {
        const uint32_t *p = b + at / 4;
        if (p[1] != Buffers || p[3] != 5 || p[0] < 96) continue;
        auto event = CompletionEvent::from(b[1], b[2], p, picture, corrupt, noOutput);
        event.picturePresent = picturePresent;
        event.reason = "closed-or-detached";
        d.completionTrace->add(event, false);
      }
    }
    const auto stale = __atomic_add_fetch(&d.stale, 1u, __ATOMIC_RELAXED);
    core.hw.note("V6 HFI stale response session %08x header %u dropped closed-or-detached 1 stale %llu",
                 b[1], b[2], (unsigned long long)stale);
    return 0;
  }
public:
  uint64_t stale = 0;
  CompletionTrace *completionTrace = nullptr;
  void (*wake)(void *) = nullptr;
  void *wakeContext = nullptr;
  template <class Tx> bool attach(unsigned slot, Tx &tx) {
    if (slot >= stream::kMaxNativeSessions || slots[slot].tx || tx.routeContext) return false;
    slots[slot] = {&tx, &tx.sessionId, &tx.r.closed, tx.generation, [](void *target, const uint32_t *b, uint32_t bytes) {
      return static_cast<Tx *>(target)->receiveRouted(b, bytes);
    }};
    tx.routeResponse = route;
    tx.routeContext = this;
    if constexpr (requires { tx.completionTrace; }) tx.completionTrace = completionTrace;
    return true;
  }
  template <class Tx> void detach(Tx &tx) {
    for (auto &slot : slots) if (slot.tx == &tx) slot = {};
    if (tx.routeContext == this) { tx.routeResponse = nullptr; tx.routeContext = nullptr; }
  }
};
} // namespace session
} // namespace pianovideo
