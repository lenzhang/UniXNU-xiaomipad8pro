// SPDX-License-Identifier: GPL-2.0-or-later
// The PianoDpu service's flip interface (B1b, docs/drivers/dpu.md section 4.1), header only: no link dependency. The caller finds the
// service by its class name (IOService::serviceMatching("PianoDpu"), registered only with piano-dpu=2; flips served with piano-dpu=2) and calls
//   service->callPlatformFunction("PianoDpuFlip", false, request, handoff, cursor, fenceObservedUs)
// Optional p4 is a pointer-sized integer, the caller's monotonic microseconds
// when it observed the producer fence retired. Zero means no sample.
// with a PianoDpuFlipRequest. It returns kIOReturnSuccess when the request was understood; the outcome is request->result:
//   surface != nullptr   scan that IOSurface out directly: its pages are mapped into an IOVA window of the DPU's SMMU bank (once per
//                        surface), the CPU caches over the rows the DPU fetches are cleaned, the pipes that scan the boot framebuffer
//                        are pointed at it with one CTL flush, and the call returns once the hardware latched it (at the next frame,
//                        < 8.4 ms at 120 Hz; at most piano-dpu-latch ms). kPianoDpuFlipShown: on the panel now, the previous surface
//                        free. kPianoDpuFlipPaused asks the caller to keep the frame queued for wake. Other refusals use the boot
//                        framebuffer fallback (the caller copies the frame there and asks for it back with surface = nullptr).
//   surface == nullptr   back to the boot framebuffer (the caller has just copied a frame there, or cleared it: what it held before is
//                        never a picture to show): returns once latched, at once when it is on the panel already. kPianoDpuFlipShown.
// A missed latch or an underrun costs its frame, not the boot: kPianoDpuFlipLatch (that frame is dropped, the one before it stays)
// and kPianoDpuFlipUnderrun (only once a streak of them gave flips up) use the boot framebuffer fallback like any refusal, and the
// next flip is served again. Flips given up answer kPianoDpuFlipOff until a later flip latches again (bounded).
// kPianoDpuFlipFault: the new frame's own memory faulted or its tiles did not decode. It latched, was taken off again (no latch time)
// and the picture before it is back; the next flip is served. Faults that name no single output, and readback failures, stop flips
// for the boot.
// Blocking (a latch wait; up to a few latch timeouts while latches are missing): call it from a thread, never with a command gate
// or a spinlock held, never from an interrupt.
// NativeGopDisplay calls it from its copy thread, after the GPU's fence wait.
#ifndef PIANO_DPU_FLIP_CLIENT_H
#define PIANO_DPU_FLIP_CLIENT_H
#include <stddef.h>
#include <stdint.h>
#include "../include/PianoDisplayProducer.h"
#include "../include/PianoDisplayLease.h"

#define kPianoDpuServiceClass "PianoDpu"
#define kPianoDpuFlipFunction "PianoDpuFlip"
#define kPianoDpuFlipVersion 1u

// Kernel-only readout for NativeGopDisplay. The callback runs outside the flip lock while the window's
// surface, wiring and CPU map are held. A null surface selects the boot framebuffer. kIOReturnBusy
// means the read must be discarded (changing or indeterminate scanout).
#define kPianoDpuScanoutFunction "PianoDpuScanout"
class OSObject;
class IOMemoryMap;
// Only the compressed callback may see a UBWC backing. Offsets are descriptor-relative.
struct PianoDpuCompressed {
  uint32_t width = 0, height = 0, seed = 0;
  uint32_t offset = 0, stride = 0, bytes = 0;
  uint32_t metaOffset = 0, metaStride = 0, metaBytes = 0;
  constexpr bool operator==(const PianoDpuCompressed &) const = default;
};
struct PianoDpuScanoutRequest {
  int (*read)(void *context, const OSObject *surface, IOMemoryMap *map, uint64_t offset, uint32_t stride);
  void *context;
  int error;                  // callback result
  int (*decode)(void *, OSObject *, OSObject *, const PianoDpuCompressed &) = nullptr;
};
// Optional second argument to PianoDpuScanout for the boot-gated snapshot diagnostic.
// A sample is available only when the corresponding try-lock succeeded.
enum class PianoDpuScanoutBusy : uint8_t { none, initialLock, finalLock, changed };
struct PianoDpuScanoutSample {
  bool available = false;
  bool surface = false;
  uint32_t base = 0, stride = 0, state = 0;
  uint64_t flips = 0, reshows = 0, toBoot = 0;
};
struct PianoDpuScanoutDiagnostics {
  PianoDpuScanoutBusy busy = PianoDpuScanoutBusy::none;
  PianoDpuScanoutSample before, after;
};
// Optional pointer-sized value in handoff. Legacy callers pass nullptr. Only pass this at a producer handoff with known completion.
constexpr uintptr_t kPianoDpuFlipProducerComplete = 1;
// For a null-surface return to splash (legacy or direct), p4 can request
// that the mapped DMA4 plane stay up. In this case p3 is a bool output.
constexpr uintptr_t kPianoDpuFlipKeepCursor = 1;
// For a null-surface direct request: only the producer's lease ends (p4). The frame stays on the panel as an ordinary flipped
// surface in PianoDpu's own window, which retains and wires it until a later flush has replaced it. kPianoDpuFlipShown: so it is.
// Anything else: nothing changed, the caller draws the boot framebuffer and asks for that.
constexpr uintptr_t kPianoDpuFlipKeepFrame = 2;
// Optional pointer-sized flag passed in p1 of "PianoDpuSwap": cursor-only swap (keeps idle power awake, counted under cursors=,
// excluded from frames= / content_frames so composed fps counts only frame presents).
constexpr uintptr_t kPianoDpuSwapCursorOnly = 1;
// Selects PianoDpuDirectRequest including for the shadow handoff. An active
// slot 1 supplies a PianoDpuCursorRequest in p3 for the same transaction.
// The producer's lease request keeps the same layout.
constexpr uintptr_t kPianoDpuFlipDirect = 2;
// Kernel-only splash handoff. Width, height and rowBytes describe the
// composed RGB pixels at the start of the inherited splash region.
constexpr uintptr_t kPianoDpuScalePrepare = 3, kPianoDpuScalePresent = 4;
constexpr uintptr_t kPianoDpuFlipCursor = 5;
// Reposition the existing cursor mapping only. The separate version also
// prevents an older provider from interpreting this selector as a base flip.
constexpr uintptr_t kPianoDpuFlipCursorMove = 8;
constexpr uint32_t kPianoDpuCursorMoveVersion = 2;
// Selector 6 serves a completed fullscreen NV12 surface on the VIG pair.
constexpr uintptr_t kPianoDpuFlipVideo = 6;
constexpr uint32_t kPianoDpuVideoVersion = 4;   // in flip.version (the direct request's is 2, the scale request's 3)
constexpr uint32_t kPianoDpuCursorVersion = 1;
constexpr uint32_t kPianoDpuCursorMaxDim = 512;  // SM8750 DMA cursor (DpuCursor.h)
constexpr char kPianoDpuCursorSwitch[] = "native-gop-display-cursor-plane";
constexpr uint32_t kPianoDpuScaleVersion = 3;
constexpr bool pianoDpuScalerEnabled(uint32_t arg) { return arg == 1; }
// Version 1 used a boolean producer flag. It must never be mistaken for a lease.
// A request without the compressed plane is shorter and is refused by its size.
constexpr uint32_t kPianoDpuDirectVersion = 2;
constexpr unsigned kPianoDpuDirectDefault = 1;
constexpr bool pianoDpuDirectEnabled(uint32_t arg, bool autonomousRefresh, bool dynamicRefresh)
{
  return arg == 1 && !autonomousRefresh && !dynamicRefresh;
}

// K11 #6: the DPU's vsync as the display tick (NativeGopDisplay's GOP vblank timer and DP head poll, audit #37/#38).
// The caller hands its provider-less IOInterruptEventSource (PianoIrq.h workLoopSource's shape); while armed, PianoDpu
// keeps the requested INTF vsync bits of TOP INTR_EN on (besides its own flush-time enable) and its SPI 83 handler
// triggers the source on each of them (interruptOccurred from primary interrupt context: the action runs on the
// caller's work loop). kIOReturnOffline: the vsync interrupt is not live (piano-dpu-irq=0, storm, not serving) — the
// caller keeps its software timer (the bounded fallback; the caller's own miss guard disarms after three misses).
// An optional p3 on arm points to a caller-owned uint64_t. The ISR stores the latest absolute timestamp there before
// triggering the source. Its storage must live until disarm returns. Callers read it atomically and treat zero as absent.
#define kPianoDpuVblankFunction "PianoDpuVblank"
#define kPianoDpuVblankVersion 1u
// TOP0 INTR bits (DpuHw.h): INTF0's vsync (the DP head) 25, INTF1's (the panel) 27.
constexpr uint32_t kPianoDpuVsyncIntf0 = 1u << 25, kPianoDpuVsyncIntf1 = 1u << 27;
struct PianoDpuVblankRequest {
  uint32_t size;    // sizeof(PianoDpuVblankRequest)
  uint32_t version; // kPianoDpuVblankVersion
  uint32_t arm;     // 1 arm, 0 disarm; p2 is always this caller's IOInterruptEventSource * (its owner keeps it until
                    // after the disarm: the slot is matched by it, so two instances never take each other's slot)
  uint32_t mask;    // the vsync bits to arm (kPianoDpuVsyncIntf0 | kPianoDpuVsyncIntf1; others ignored)
  uint32_t outLive; // out: 1 while the vsync interrupt is live
};

enum PianoDpuFlipResult : uint32_t {
  kPianoDpuFlipShown = 0,     // latched: on the panel
  kPianoDpuFlipOff,           // not serving: flips disabled, not ready yet, flips given up for a while (a later flip takes
                               // them back), or off for the boot after a memory fault
  kPianoDpuFlipFormat,        // not 'BGRA' (8-bit): 'RGhA' half float, 'b3a8' and the rest are copied
  kPianoDpuFlipPlanes,        // a planar surface
  kPianoDpuFlipSize,          // smaller than the panel, or larger than a 32 MiB window
  kPianoDpuFlipStride,        // row bytes above 0xffff, below the panel's 12800, or not a multiple of 64
  kPianoDpuFlipAlign,         // the pixels' offset in the memory is not a multiple of 64
  kPianoDpuFlipMemory,        // the memory could not be prepared, listed (4 KiB pages inside XNU's RAM) or mapped
  kPianoDpuFlipSlots,         // no window free (all are on screen, pending, or held by a flush that did not latch)
  kPianoDpuFlipClean,         // required pixel clean failed
  kPianoDpuFlipLatch,         // the hardware did not latch in time: this frame is dropped (the one before it stays; flips go on)
  kPianoDpuFlipFault,         // the frame faulted and is off the panel again: copy it. An uncertain retirement retains pins
  kPianoDpuFlipUnderrun,      // the frames underran in a row and flips were given up: the boot framebuffer is back (one underrun
                               // alone leaves the frame on the panel: kPianoDpuFlipShown)
  kPianoDpuFlipVersionMismatch,
  kPianoDpuFlipPaused,        // panel asleep or unsafe: keep the request and retry after wake
  kPianoDpuFlipPlan,          // unqualified crossbar or slot move
  kPianoDpuFlipFence,         // missing producer completion for this swap
  kPianoDpuFlipStale,         // the backing or seed changed since the handoff
  kPianoDpuFlipIndeterminate, // retain both backings; only a confirmed shadow handoff can retire them
  kPianoDpuFlipCursorRefused, // slot 1 could not be presented by the hardware cursor
  kPianoDpuFlipScale,         // a frame of another size than the panel: the scaler, its clock at this rate or its vote does not take it
  kPianoDpuFlipResults
};
// Refused for what the frame itself is: offered again as it is, it is refused again. (The idea is yzddmr6/onepluspad-2pro-macos
// 527347ec's sm8750DpuFlipPasses; the reasons are this client's.)
constexpr bool pianoDpuFlipFinal(uint32_t result)
{
  switch (result) {
  case kPianoDpuFlipFormat: case kPianoDpuFlipPlanes: case kPianoDpuFlipSize: case kPianoDpuFlipStride: case kPianoDpuFlipAlign:
  case kPianoDpuFlipVersionMismatch: case kPianoDpuFlipScale: return true;
  default: return false;
  }
}

// The panel's IOMFB work loop subscribes with a provider-less IOInterruptEventSource
// in p2. Status returns NotReady for a blanked scanout awaiting native pixels
// and Offline for permanent quarantine.
constexpr char kPianoDpuScaleRecoveryFunction[] = "PianoDpuScaleRecovery";
enum class PianoDpuScaleRecovery : uintptr_t { status, attach, detach, complete };

struct PianoDpuFlipRequest {
  uint32_t size;              // sizeof(PianoDpuFlipRequest)
  uint32_t version;           // kPianoDpuFlipVersion
  // in (surface == nullptr: back to the boot framebuffer, the rest ignored)
  void *surface;              // the IOSurface (an OSObject): the window cache's key; retained while it has a window
  void *memory;               // its IOMemoryDescriptor (retained and prepared while it has a window)
  uint64_t offset;            // the pixels' offset in that memory (base offset or explicit plane offset)
  uint64_t rowBytes, width, height;
  uint32_t format;            // the SSPP fetch format, e.g. 'BGRA' for verified linear BGRA storage
  uint32_t planes;            // its plane count (0 or 1 for 'BGRA')
  uint32_t copyUs;            // the caller's mean copy time so far (0: unknown): what a flip saves, for PianoDpu's log
  // out
  uint32_t result;            // PianoDpuFlipResult
  uint32_t latchUs;           // flush to latch
  uint32_t workUs;            // the CPU time of the flip itself (map, clean, program)
  uint32_t flushMask;         // the CTL_FLUSH bits this request wrote (0: nothing went out; a refused request: its last flush)
  uint32_t latchFrame;        // INTF1's FRAME_COUNT when the latch was observed (0: no flush went out)
  uint64_t latchTimeAbs;      // absolute time of the INTF1 interrupt at CTL acceptance, zero without that IRQ
  uint64_t latchSeq;          // panel IRQ sequence, independent of unrelated MDSS sources
};
// Selector 7 is kernel-only. V5 carries the modifier and the producer-owned
// extent of each plane. V1 did not establish either property.
namespace pianodpu::flip {
constexpr uintptr_t kPianoDpuFlipUbwc = 7;
constexpr uint32_t kUbwcVersion = 5;
constexpr uint64_t kQcomCompressed = (5ull << 56) | 1;
struct UbwcFrame {
  uint64_t metaOffset = 0, metaStride = 0;
  uint64_t modifier = 0, metaBytes = 0, dataBytes = 0;
  uint32_t seed = 0;  // sampled at handoff, including zero after wrap
};
struct UbwcRequest {
  PianoDpuFlipRequest flip;
  UbwcFrame plane;
  bool producerComplete = false;
};
} // namespace pianodpu::flip

// Selector 9 is kernel-only: a frame, a cursor or both for the DisplayPort output (DpuExternal.h). The output runs between the DP
// service's connect and disconnect, and only for the generation of its head: kPianoDpuFlipPaused means it does not, and the caller
// keeps the frame for the next one. A cursor the hardware cannot show is left out and the frame still shows.
// Adapted from yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/display/Sm8750Dpu/Sm8750DpuFlipClient.h
// (SPDX-License-Identifier: BSD-2-Clause-Patent; Copyright (c) 2026, Leo Zhang. All rights reserved.).
constexpr uintptr_t kPianoDpuFlipExternal = 9;
constexpr uint32_t kPianoDpuExternalVersion = 6;
enum class PianoDpuExternalCursorOp : uint32_t { keep, hide, show };
struct PianoDpuExternalCursor {
  PianoDpuExternalCursorOp op = PianoDpuExternalCursorOp::keep;
  uint32_t format = 0;                                  // 'BGRA', straight alpha
  void *surface = nullptr, *memory = nullptr;           // as in PianoDpuFlipRequest
  uint64_t offset = 0, rowBytes = 0, width = 0, height = 0;
  int32_t x = 0, y = 0;                                 // where the surface's pixel (0, 0) goes
  int32_t glyphX = 0, glyphY = 0, glyphW = 0, glyphH = 0; // the part of it that is drawn
  uint32_t result = kPianoDpuFlipShown;                 // out
};
struct PianoDpuExternalRequest {
  PianoDpuFlipRequest flip;   // size == sizeof(PianoDpuExternalRequest); version == kPianoDpuExternalVersion
  uint64_t generation = 0;
  bool producerComplete = false;
  bool keepBase = false;      // the frame on the output stays: only the cursor
  bool compressed = false;    // plane says how
  pianodpu::flip::UbwcFrame plane;
  PianoDpuExternalCursor cursor;
};

// CTL_FLUSH's bit of the cursor plane's own pipe (DMA4; DpuHw.h kPipes, pinned in DpuFlip.h against overlay::kCursorFlush). A cursor
// request that flushed anything beside it re-latched the mixer stages or the CTL with it (a show, a hide): what the flip trace counts.
constexpr uint32_t kPianoDpuCursorPipeFlush = 1u << 13;

struct PianoDpuDirectRequest {
  PianoDpuFlipRequest flip;  // size == sizeof(PianoDpuDirectRequest); version == kPianoDpuDirectVersion
  uint32_t activeSlots, changedSlots;
  uint32_t seed;
  pianodisplay::Fence producer;
  // A trusted producer's retained OSObject. It excludes writers and keeps
  // the cache attributes stable for this exact backing and rendered seed.
  // It certifies successful GPU completion for the offered revision and the
  // opaque RGB SDR desktop contract. Exclusion survives GPU teardown.
  void *lease;
  // The producer drew UBWC into this same backing (modifier nonzero; flip.offset and rowBytes are the tiles). Zero: rows.
  pianodpu::flip::UbwcFrame plane;
};

inline pianodisplay::LeaseFailure pianoDpuLeaseRequestFailure(const PianoDpuDirectRequest &r)
{
  using F = pianodisplay::LeaseFailure;
  if (r.flip.version != kPianoDpuDirectVersion) return F::requestVersion;
  if (r.flip.size < sizeof(r)) return F::requestSize;
  if (!r.flip.surface) return F::requestSurface;
  if (!r.flip.memory) return F::requestMemory;
  if (!r.seed) return F::requestSeed;
  if (!r.producer.fresh()) return F::requestProducer;
  return r.lease ? F::requestOccupied : F::none;
}

inline bool pianoDpuValidLeaseRequest(const PianoDpuDirectRequest &r)
{
  return pianoDpuLeaseRequestFailure(r) == pianodisplay::LeaseFailure::none;
}

// A detached two-plane '420v' (video range) for the base VIG pair. flip.format is '420v', flip.planes 2, flip.width/height the luma
// extent, flip.offset/rowBytes plane 0; offset1/rowBytes1 are plane 1 (the interleaved CbCr), its offset from the start of the memory.
// matrix: 0 BT.709 limited, 1 BT.601 limited (scaler::Matrix).
struct PianoDpuVideoRequest {
  PianoDpuFlipRequest flip;
  uint64_t offset1, rowBytes1;
  uint32_t matrix;
  bool producerComplete;
  uint32_t routeReason;       // out: a refusal's first failing check (pianoDpuRouteReason); 0 otherwise
};

enum class PianoDpuCursorOp : uint32_t { update, clear, displayOff, displayOn };
enum class PianoDpuCursorResult : uint32_t {
  shown, off, format, size, mapping, clean, route, readback, direct, scaled,
  paused, frame, shadow, latch, fault, underrun, count
};
constexpr const char *kPianoDpuCursorResults[] = {
  "shown", "off", "format", "size", "mapping", "clean", "route", "readback", "direct", "scaled",
  "paused", "frame", "shadow", "latch", "fault", "underrun"
};
static_assert(sizeof kPianoDpuCursorResults / sizeof *kPianoDpuCursorResults == unsigned(PianoDpuCursorResult::count));

// A route refusal's first failing sub-check (PianoDpu's cursorRoute, DpuFlip.h): the boot path's crossbar, the SMMU bank, the two
// VIG pipes, the CTLs and the two mixers are compared with what the cursor plane needs before DMA4 is staged. PianoDpu counts every
// route refusal per check and notes each new one once; a request refused with route carries the word in routeReason, and
// NativeGopDisplay's flip-mode line prints it ("route.pipe1-qseed=N"). side: the pipe or mixer (0/1) for the pipe* and lm* checks,
// the CTL's index for ctl*; stage: the mixer's foreground stage (0..10) for the lm* stage checks. 0: none.
enum class PianoDpuRouteCheck : uint8_t {
  none = 0,
  base,      // no cursor base plan: the boot path is not CTL0 with exactly two pipes, or piano-dpu-flush replaces the mask
  counter,   // INTF1's frame counter did not run at setup
  bond,      // bondedDirect(): CTL0 drives INTF1+INTF2 with master 2 and the two links' timing and line phase agree
  smmuSctlr, smmuTtbr0, smmuTcr, smmuTcr2, smmuMair0, smmuS2cr, smmuSmr,   // the bank is no longer as this driver installed it
  pipeIndex, pipeOffset, pipeMultirect, pipeQseed, pipeAddr, pipeStride, pipeUnpack, pipeOpMode, pipeFormat,   // the VIG fetch
  ctlIntf, ctlTop, ctlFetch, ctlPipe, ctlLayer, ctlWb, ctlCwb, ctlFlush,   // CTL<n>: its path, its active masks, a pending flush
  lmOpMode, lmOutSize, lmBg, lmStageSource, lmStageBlend, lmStageAlpha,   // the mixers' side, size, background and blend stages
  pipeSrcSize, pipeSrcXy, pipeOutSize, pipeOutXy,   // the VIG<side> geometry the mixer loop reads
  count
};
constexpr unsigned kPianoDpuRouteChecks = unsigned(PianoDpuRouteCheck::count);
constexpr uint32_t pianoDpuRouteReason(PianoDpuRouteCheck check, unsigned side = 0, unsigned stage = 0)
{
  return uint32_t(check) | uint32_t(side) << 8 | uint32_t(stage) << 12;
}
inline unsigned pianoDpuRouteSide(uint32_t reason) { return (reason >> 8) & 0xfu; }
inline unsigned pianoDpuRouteStage(uint32_t reason) { return (reason >> 12) & 0xfu; }

// The name as the logs print it: "bond", "smmu-ttbr0", "pipe1-qseed", "ctl0-flush", "lm1-stage5", "lm1-stage5-blend". Writes at
// most size - 1 characters and the terminator; returns the length, as snprintf.
inline size_t pianoDpuRouteReasonName(uint32_t reason, char *out, size_t size)
{
  using C = PianoDpuRouteCheck;
  static const char *const kChecks[] = {
    "", "base", "counter", "bond", "sctlr", "ttbr0", "tcr", "tcr2", "mair0", "s2cr", "smr",
    "index", "offset", "multirect", "qseed", "addr", "stride", "unpack", "opmode", "format",
    "intf", "top", "fetch", "pipe", "layer", "wb", "cwb", "flush",
    "opmode", "outsize", "bg", "", "", "", "srcsize", "srcxy", "outsize", "outxy",
  };
  static_assert(sizeof kChecks / sizeof *kChecks == unsigned(C::count));
  const unsigned check = reason & 0xffu;
  if (size) out[0] = 0;
  if (!check || check >= unsigned(C::count)) return 0;
  const unsigned side = pianoDpuRouteSide(reason), stage = pianoDpuRouteStage(reason);
  // What the side names: the VIG pipe (pipe*), the CTL (ctl*) or the mixer (lm*); nothing for the whole-route checks.
  const bool pipe = (check >= unsigned(C::pipeIndex) && check <= unsigned(C::pipeFormat)) || check >= unsigned(C::pipeSrcSize);
  const bool ctl = check >= unsigned(C::ctlIntf) && check <= unsigned(C::ctlFlush);
  const bool lm = check >= unsigned(C::lmOpMode) && check <= unsigned(C::lmStageAlpha);
  const bool smmu = check >= unsigned(C::smmuSctlr) && check <= unsigned(C::smmuSmr);
  const bool stageCheck = check >= unsigned(C::lmStageSource) && check <= unsigned(C::lmStageAlpha);
  size_t n = 0;
  const auto put = [&](char c) { if (n + 1 < size) out[n] = c; ++n; };
  const auto text = [&](const char *s) { while (*s) put(*s++); };
  const auto number = [&](unsigned v) {
    if (v >= 10) put(char('0' + v / 10));
    put(char('0' + v % 10));
  };
  if (smmu) text("smmu-");
  if (pipe) { text("pipe"); number(side); put('-'); }
  if (ctl) { text("ctl"); number(side); put('-'); }
  if (lm) { text("lm"); number(side); put('-'); }
  if (stageCheck) {
    text("stage");
    number(stage);
    if (check == unsigned(C::lmStageBlend)) text("-blend");
    if (check == unsigned(C::lmStageAlpha)) text("-alpha");
  } else {
    text(kChecks[check]);
  }
  if (size) out[n < size ? n : size - 1] = 0;
  return n;
}

// A null glyph surface hides it. The frame field starts with the shared ABI
// header; its result reports the legacy flip outcome when flipFrame is true.
struct PianoDpuCursorRequest {
  PianoDpuFlipRequest frame;
  PianoDpuFlipRequest glyph;
  PianoDpuCursorOp op = PianoDpuCursorOp::update;
  bool flipFrame = false, producerComplete = false, imageChanged = false;
  int32_t glyphX = 0, glyphY = 0, glyphW = 0, glyphH = 0, x = 0, y = 0;
  uint32_t glyphSeed = 0;
  PianoDpuCursorResult result = PianoDpuCursorResult::off;
  bool flushed = false, moved = false;
  bool usingBoot = false; // the base has returned to the splash, including after a watchdog revert
  bool newSurface = false, newSeed = false;
  uint32_t cacheMode = 0; // IOSurface's reported mode, 0 when unavailable
  uint32_t routeReason = 0; // out: a route refusal's first failing check (pianoDpuRouteReason); 0 otherwise
};

inline const char *pianoDpuFlipResultName(uint32_t r)
{
  static const char *const names[kPianoDpuFlipResults] = {"shown", "off", "format", "planes", "size", "stride", "align", "memory",
                                                           "slots", "clean", "latch", "fault", "underrun", "version", "paused",
                                                           "plan", "fence", "stale", "indeterminate", "cursor", "scale"};
  return r < kPianoDpuFlipResults ? names[r] : "?";
}

// How a surface's memory is prepared (wired) by a driver that is not its only holder: PianoDpu for a window, NativeGopDisplay's copy
// for its kept map. XNU's IOGeneralMemoryDescriptor remembers a FIRST prepare of kIODirectionOut as "prepared read only" until the last
// complete, and refuses every later prepare that may write (kIODirectionNone: the memory's own direction, InOut for an IOSurface) with
// kIOReturnNotWritable and an "IOMemoryDescriptor ... prepared read only" report. So a read-only first holder locks the others out:
// 2026-11-15 (zcflip1, zcflip-nc1) PianoDpu's windows prepared WindowServer's three frames kIODirectionOut at the first flips, kept
// them for reuse, and every later copy of a frame failed to map (black for the rest of the boot). The rule: prepare with the memory's
// own direction; read-only only when that is refused (someone else made it read-only, or it cannot be written). prepare(readOnly)
// returns true on success. pianoPrepareNone: not prepared (nothing to complete).
enum PianoPrepared : uint8_t { pianoPrepareNone = 0, pianoPrepareShared, pianoPrepareReadOnly };
template <class Prepare>
inline PianoPrepared pianoPrepareSurface(Prepare prepare)
{
  if (prepare(false)) return pianoPrepareShared;
  if (prepare(true)) return pianoPrepareReadOnly;
  return pianoPrepareNone;
}

#endif
