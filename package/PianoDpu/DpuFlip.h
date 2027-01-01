// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu B1b: zero-copy scanout (docs/drivers/dpu.md sections 4.2 and 8). The pipes the boot loader left scanning the boot
// framebuffer (the B1a survey's path) are pointed at another buffer by their source address and stride alone, with one CTL flush; the
// hardware latches the new values at the next frame start (video mode: no START) and CTL_FLUSH reads back 0 for the pipes' bits once
// it did. Below 4 GiB nothing of XNU's: a surface is reached through the DPU's SMMU bank (DpuSmmu.h).
//
// Portable (host tests in tests/dpu_flip_host.cpp): the hardware is an Hw object (the kernel's is in DpuFlip.cpp):
//   uint32_t rd(uint64_t pa); void wr(uint64_t pa, uint32_t v); void barrier()   MDSS/DPU registers (physical addresses)
//   uint32_t smmuRd(uint32_t off); void smmuWr(uint32_t off, uint32_t v)        the apps SMMU (offsets from kSmmu)
//   uint64_t nowUs(); void delayUs(uint32_t); void sleepMs(uint32_t); void sleepLatchPollUs(uint32_t)
//   uint32_t clientVsync() const                  the vsync bits a PianoDpuVblank client owns (0: none)
//   void withTlbLock(f)                           f with the bank's TLB and fault registers to itself (the DisplayPort output uses them too)
//   void vsyncArm(); bool waitVsync(uint32_t us)   the vsync wake-up (true: the interrupt woke it; polled: false after ~1 ms)
//   void attachIrq()                                the MDSS SPI's handler (serviceIrq), once, after setup() found the line low
//   bool irqLive(); void irqMiss(); void irqDelivered(); uint32_t takeIrqBits()   the SPI's state, the status bits its handler cleared
//   uint64_t irqCount()                             the SPI's entries so far (for the summary)
//   void clean(const void *p, size_t n)            the CPU caches over [p, p + n) to the point of coherency (the tables)
//   bool allocTables(uint64_t **cpu, uint64_t *pa); bool allocGuard(uint64_t *pa)
//   uint64_t surfaceLength(const PianoDpuFlipRequest &)                         the memory's length
//   bool surfaceBackingCurrent(const PianoDpuFlipRequest &)                    the surface still uses this descriptor
//   bool surfaceMap(const PianoDpuFlipRequest &, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
//                                                prepared (wired), listed as 4 KiB pages
//   void surfaceLease(void *cookie, void *lease)                                  set or release (nullptr) the window's producer lease
//   uint32_t surfaceCacheMode(void *cookie)                                      IOSurface allocation mode (0 if unknown)
//   uint64_t surfaceWimgGeneration(void *cookie)                                 the kernel's generation of the pages' attributes (0: none)
//   CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)           physical attributes of a page list or PTEs
//   bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)  PoC clean through the DRAM aperture
//   void surfaceRelease(void *cookie)
//   bool cursorTestBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)   DMA4 test glyph, drawn and cleaned
//   void note(const char *fmt, ...)                 one "PianoDpu: ..." line
// Every entry point is called with the caller's lock held (one flip at a time).
//
// An SMMU fault costs the frame it happened in (fault, chargeFault): the bank terminates that access and goes on (DpuSmmu.h HUPCF), the
// address says whose it was. A new frame that faults in its own window is taken off again (withdraw): the picture before it goes back,
// both links pass it, then the window is let go. A fault of the frame shown is counted like an underrun. One that names no single
// output (a write, a stall, a bank that is not ours, several while the external output scans too) stops flips for the boot (revert).
// Counting a fault for its output and going on: the idea of yzddmr6/onepluspad-2pro-macos 1169f7094c06 and c7efd7cf8c7e
// (BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.); UPSTREAM.
// A latch that does not come within piano-dpu-latch ms, or an underrun (TOP INTR 26/28) seen at a latch, costs its frame only
// (Recovery below): the frame is dropped and counted, the one before it stays on the panel, the next flip is served as any other.
// missStreak of them in a row give flips up for a while (the boot framebuffer back, copies), a clean flip later takes them back, and
// both are bounded. The old buffer is never released before the new one latched: what a flush that did not latch can still reach
// stays mapped (Recovery::held) until a latch of those pipes comes.
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif
#include "DpuClean.h"
#include "DpuSmmu.h"
#include "DpuExternalDma.h"
#include "DpuCadence.h"
#include "DpuCursorPlan.h"
#include "DpuFlipRing.h"
#include "DpuLatchSchedule.h"
#include "DpuBandwidth.h"
#include "DpuModes.h"
#include "DpuMdpClock.h"
#include "DpuStill.h"
#include "DpuOverlayPlan.h"
#include "DpuScaler.h"
#include "DpuUbwc.h"
#include "PianoDpuFlipClient.h"

namespace pianodpu {
namespace flip {

// ------------------------------------------------------------------------------------------------------------------ facts
// TOP0 interrupts (msm dpu_hw_interrupts: INTR_EN +0x10, INTR_STATUS +0x14, INTR_CLEAR +0x18; the status latches whether or not the
// bit is enabled, msm clears every set bit and masks by the enable afterwards): INTF1 vsync 27, underruns INTF1 26 / INTF2 28.
constexpr uint32_t kTopIntrClear = 0x018;
constexpr uint32_t kVsyncIntf1 = 1u << 27, kUnderrunBits = 1u << 26 | 1u << 28;
// MDSS HW_INTR_STATUS bit 0: the DPU (its hwirq 0); the MDSS line is GIC SPI 83, level high (DT display-subsystem@ae00000).
constexpr uint32_t kMdssIntrMdp = 1u << 0;
constexpr uint32_t kSpiMdss = 83;
constexpr uint32_t kFormatAlphaEnable = 1u << 8;   // SRC_FORMAT SRCC3_EN: per-pixel alpha
constexpr uint32_t kFourccBgra = 0x42475241u;      // 'BGRA'
constexpr uint32_t kFourccLosslessBgra = 0x26424741u;  // '&BGA'
constexpr uint32_t kFormatFrameMask = 3u << 30, kFormatUbwc = 2u << 30;
constexpr uint32_t kOpBwcEnable = 1u;
// UBWC 5.0 (SM8750: ubwc_5_0_hbb16) for a non-YUV, non-DX RGB format, as Linux's dpu_hw_setup_format_impl programs it since
// 258b080dc280 ("fix SSPP_UBWC_STATIC_CTRL programming on UBWC 5.x+"): STATIC_CTRL BIT(30) | BIT(31); FETCH_CONFIG the reset
// value 0x87 with highest_bank_bit - 13 in bits 18+ (HBB16: 3); UBWC_ERROR_STATUS cleared by writing BIT(31) after the format.
// Direct uses the native RGBA tile order for immutable BGRA8 textures.
// DpuSurvey::decodeFormat assigns R=2, G=0, B=1, A=3.
constexpr uint32_t kTileUnpack = 0x03010002;
constexpr uint32_t kUbwcStaticRgb = 1u << 30 | 1u << 31;
constexpr uint32_t kFetchConfigUbwc = 0x87u | (ubwc::kHighestBankBit - 13u) << 18;
constexpr uint32_t kUbwcErrorClear = 1u << 31;   // the clear request, not a decode error bit
constexpr uint32_t kRowAlign = 64;                 // rows and offsets: multiples of 64 bytes (the policy: see checkSurface)

// The SPI handler: what the MDSS line carries now. Clears the DPU's enabled status bits (the line drops) and returns them; 0 is a
// stray (the caller's storm guard counts it).
template <class Rd, class Wr>
uint32_t serviceIrq(Rd rd, Wr wr)
{
  const uint32_t top = rd(kMdss + kMdssIntrStatus);
  if (top == UINT32_MAX || !(top & kMdssIntrMdp)) return 0;
  const uint32_t status = rd(kMdp + kTopIntrStatus), enable = rd(kMdp + kTopIntrEn);
  if (status == UINT32_MAX || enable == UINT32_MAX) return 0;
  const uint32_t mine = status & enable;
  if (mine) wr(kMdp + kTopIntrClear, mine);
  return mine;
}

// --------------------------------------------------------------------------------------------------------------- the path
// One pipe of the boot framebuffer's path, as found (what the revert writes back) and where each of its rects starts in it.
struct PipeState {
  unsigned pipe = 0;          // kPipes index
  bool multirect = false;     // rect 1 fetches too (SRC1, YSTRIDE0's upper half, SRC_FORMAT_REC1)
  uint32_t addr[2] = {0, 0}, offset[2] = {0, 0}, ystride0 = 0, format[2] = {0, 0};
  uint32_t unpack = 0, opMode = 0;
  uint32_t addr2 = 0, ystride1 = 0, ubwcStatic = 0, fetchConfig = 0, srcXy = 0, srcSize = 0;
  uint32_t ubwcSrcXy() const
  {
    const auto origin = splashOrigin(addr[0], kSplashStride, srcXy, 4);
    return origin.y << 16 | origin.x;
  }
  uint32_t ubwcFormat() const { return (format[0] & ~(kFormatFrameMask | kFormatAlphaEnable)) | kFormatUbwc; }
};
struct FlipPath {
  bool ok = false;
  const char *why = nullptr;
  int ctl = -1;
  uint32_t flushMask = 0;
  unsigned count = 0;         // pipes
  PipeState pipe[4];
  unsigned rects = 0;
  bool alpha = false;         // a rect's format uses per-pixel alpha: cleared while a surface is shown
  bool counter = false;       // INTF1's frame counter runs
  uint64_t flushPa() const { return kMdp + kCtlBase + kCtlStride * unsigned(ctl) + kCtlFlush; }
};
inline FlipPath flipPath(const Survey &s, uint32_t flushOverride)
{
  FlipPath f;
  if (!s.clocks.readable) {
    f.why = "the display clocks' gate is closed: nothing was surveyed";
    return f;
  }
  const Path p = viewPath(s);
  f.ctl = p.ctl;
  f.alpha = p.alpha;
  f.counter = viewIntf(s.intfs[1]).frameCounter;
  if (p.ctl < 0) f.why = "no CTL drives INTF1/INTF2";
  else if (!p.view.video) f.why = "the CTL is in command mode (a flip there needs START)";
  else if (!p.splashRects) f.why = "no pipe fetches the boot framebuffer";
  else if (!p.flippable) f.why = "the boot framebuffer's pipes need more than an address change ('BGRA' linear, stride 12800)";
  else if (!p.stagedOk) f.why = "a pipe of the boot framebuffer is not staged in the CTL's mixers";
  if (f.why) return f;
  for (unsigned i = 0; i < kPipeCount; ++i) {
    if (!((p.splashPipes >> i) & 1u)) continue;
    const PipeRegs &r = s.pipes[i];
    const PipeView v = viewPipe(r);
    if (v.rect1 && !(v.fromSplash[0] && v.fromSplash[1])) {
      f.why = "a multirect pipe with one rect outside the boot framebuffer";
      return f;
    }
    if (f.count == 4) {
      f.why = "more than four pipes fetch the boot framebuffer";
      return f;
    }
    PipeState &ps = f.pipe[f.count++];
    ps.pipe = i;
    ps.multirect = v.rect1;
    ps.ystride0 = r.ystride[0];
    ps.format[0] = r.format;
    ps.format[1] = r.format1;
    ps.unpack = r.unpack;
    ps.opMode = r.opMode;
    ps.addr2 = r.addr[2];
    ps.ystride1 = r.ystride[1];
    ps.ubwcStatic = r.ubwcStatic;
    ps.fetchConfig = r.fetchConfig;
    ps.srcXy = r.srcXy;
    ps.srcSize = r.srcSize;
    for (unsigned k = 0; k < (v.rect1 ? 2u : 1u); ++k) {
      ps.addr[k] = v.addr[k];
      ps.offset[k] = v.addr[k] - uint32_t(kSplash);
      ++f.rects;
    }
  }
  f.flushMask = flushOverride ? flushOverride : flipFlushMask(p.splashPipes);
  f.ok = true;
  return f;
}

// Where the pipes fetch: the address of the boot framebuffer's pixel (0, 0) in the buffer shown, and its row bytes. A rect that starts
// at offset o in the boot framebuffer (row o / 12800, byte o % 12800) starts at the same row and byte of that buffer.
struct Target {
  uint32_t base = uint32_t(kSplash), stride = kSplashStride;
  bool surface = false;       // not the boot framebuffer (the alpha bit cleared when the path has one)
  overlay::BaseSize scale{};
  // The fullscreen NV12 video (docs/drivers/dpu.md "YUV base plane, increment 2"): the luma extent (empty: the BGRA
  // base above), base/stride then address plane 0 and base1/stride1 plane 1 (the interleaved CbCr).
  overlay::BaseSize video{};
  uint32_t base1 = 0, stride1 = 0;
  scaler::Matrix matrix = scaler::Matrix::bt709Limited;
  PianoDpuCompressed compressed{};
  bool ubwc = false;           // base and stride are the bitstream, base1 and stride1 are metadata
};
constexpr uint32_t rectAddress(uint32_t offset, const Target &t)
{
  return t.base + (offset / kSplashStride) * t.stride + offset % kSplashStride;
}
// The same program in the pipes but for the addresses and the pitch: a flip from one to the other writes nothing else of the route
// the cursor plane needs (Flipper::cursorRoute).
inline bool sameProgram(const Target &a, const Target &b)
{
  return a.surface == b.surface && a.scale == b.scale && a.video == b.video && a.matrix == b.matrix && a.ubwc == b.ubwc;
}
inline bool sameTarget(const Target &a, const Target &b)
{
  return a.base == b.base && a.stride == b.stride && a.surface == b.surface && a.scale == b.scale && a.video == b.video &&
         a.base1 == b.base1 && a.stride1 == b.stride1 && a.matrix == b.matrix && a.ubwc == b.ubwc &&
         a.compressed == b.compressed;
}
// What the pipes fetch and how, without the revision drawn there: a surface drawn again keeps its program.
inline bool sameFetch(const Target &a, Target b)
{
  b.compressed.seed = a.compressed.seed;
  return sameTarget(a, b);
}
// Two programs that read one backing differently, wherever its windows are: rows against tiles, or tiles at another place.
inline bool readsDifferently(const Target &a, const Target &b)
{
  auto x = a.compressed, y = b.compressed;
  x.seed = y.seed = 0;
  return a.ubwc != b.ubwc || (a.ubwc && !(x == y));
}

// The surface rules (the 'BGRA' requests NativeGopDisplay sends). Rows and offsets in multiples of 64 bytes is this driver's policy,
// not a measured DPU limit: the boot framebuffer's 12800 and msm's buffers on this DPU (32-pixel aligned pitch, 128 bytes) satisfy
// it, an odd surface is copied instead. Only plain 'BGRA' is taken: an '&BGA' frame (27.3's WindowServer framebuffers) arrives here
// already normalized by its producer (NativeGopDisplay, native-gop-display-flip-lossless=1: plane 0's offset and rows as 'BGRA'),
// since this driver has no plane accessors to repair a top-level layout itself.
struct Need {
  uint32_t result = kPianoDpuFlipShown;
  uint64_t bytes = 0, offset = 0; // descriptor span covering every fetched plane
};
// An output's size and the bytes of one of its windows.
struct Extent {
  uint32_t width = kPanelWidth, height = kPanelHeight, slotBytes = smmu::kSlotBytes;
};
inline Need checkUbwc(const PianoDpuFlipRequest &r, const UbwcFrame &u, const Extent &x = {})
{
  if (u.modifier != kQcomCompressed || (r.format != kFourccBgra && r.format != kFourccLosslessBgra)) return {kPianoDpuFlipFormat};
  // Only the named data and flag planes are fetched. Auxiliary metadata is inert.
  if (r.planes < 2) return {kPianoDpuFlipPlanes};
  if (r.width < x.width || r.height < x.height || r.width > UINT16_MAX || r.height > UINT16_MAX)
    return {kPianoDpuFlipSize};
  const auto align = [](uint64_t n, uint64_t a) { return (n + a - 1) & ~(a - 1); };
  if (r.rowBytes < r.width * 4 || r.rowBytes > UINT16_MAX || r.rowBytes % 256 ||
      u.metaStride < align((r.width + 15) / 16, 64) || u.metaStride % 64 || u.metaStride > UINT16_MAX) return {kPianoDpuFlipStride};
  if (r.offset % 4096 || u.metaOffset % 64) return {kPianoDpuFlipAlign};

  // DPU RGB UBWC reserves padded scanlines and rounds each plane's footprint up to 4 KiB.
  const uint64_t limit = x.slotBytes - smmu::kGuardPages * 4096ull;
  const uint64_t dataBytes = align(r.rowBytes * align(r.height, 16), 4096);
  const uint64_t metaBytes = align(u.metaStride * align((r.height + 3) / 4, 16), 4096);
  if (dataBytes > u.dataBytes || metaBytes > u.metaBytes ||
      r.offset > limit || u.metaOffset > limit || u.dataBytes > limit - r.offset || u.metaBytes > limit - u.metaOffset)
    return {kPianoDpuFlipSize};
  const uint64_t dataEnd = r.offset + u.dataBytes, metaEnd = u.metaOffset + u.metaBytes;
  if (r.offset < metaEnd && u.metaOffset < dataEnd) return {kPianoDpuFlipSize};
  const uint64_t start = u.metaOffset < r.offset ? u.metaOffset : r.offset;
  return {kPianoDpuFlipShown, (dataEnd > metaEnd ? dataEnd : metaEnd) - start, start};
}

inline Need checkSurface(const PianoDpuFlipRequest &r, uint32_t version = kPianoDpuFlipVersion,
                         const UbwcFrame *ubwc = nullptr, const Extent &x = {})
{
  Need n;
  if (r.size < sizeof(PianoDpuFlipRequest) || r.version != version) return {kPianoDpuFlipVersionMismatch};
  if (ubwc) return checkUbwc(r, *ubwc, x);
  if (r.format != kFourccBgra) n.result = kPianoDpuFlipFormat;
  else if (r.planes > 1) n.result = kPianoDpuFlipPlanes;
  else if (r.width < x.width || r.height < x.height) n.result = kPianoDpuFlipSize;
  else if (r.rowBytes > 0xffff || r.rowBytes < uint64_t(x.width) * 4 || r.rowBytes % kRowAlign) n.result = kPianoDpuFlipStride;
  else if (r.offset % kRowAlign) n.result = kPianoDpuFlipAlign;
  if (n.result != kPianoDpuFlipShown) return n;
  n.offset = r.offset;
  n.bytes = (uint64_t(x.height) - 1) * r.rowBytes + uint64_t(x.width) * 4;
  if (r.offset > x.slotBytes || r.offset + n.bytes + 4096 > x.slotBytes - smmu::kGuardPages * 4096ull)
    n.result = kPianoDpuFlipSize;
  return n;
}

// A video frame's second plane and colour matrix (the PianoDpuVideoRequest's words past the flip request).
struct VideoFrame {
  uint64_t offset1 = 0, rowBytes1 = 0;
  scaler::Matrix matrix = scaler::Matrix::bt709Limited;
};
constexpr uint32_t kFourcc420v = 0x34323076u;   // '420v': video-range two-plane 4:2:0 (the CSC table covers it; 420f has none)
// The surface rules for a 420v frame: the luma plane (offset, rowBytes) and the CbCr plane (VideoFrame) each in multiples of 64 bytes,
// plane 1 after plane 0, both inside the guarded window, a size the VIG pair can take (validYuvSize). need.bytes runs from plane 0's
// offset to the end of the CbCr plane's last row, so the clean and the mapping checks cover both planes and the gap.
inline Need checkVideo(const PianoDpuFlipRequest &r, const VideoFrame &v)
{
  Need n;
  n.offset = r.offset;
  if (r.size < sizeof(PianoDpuFlipRequest) || r.version != kPianoDpuVideoVersion) n.result = kPianoDpuFlipVersionMismatch;
  else if (r.format != kFourcc420v) n.result = kPianoDpuFlipFormat;
  else if (r.planes != 2) n.result = kPianoDpuFlipPlanes;
  else if (r.width > UINT32_MAX || r.height > UINT32_MAX ||
           !overlay::validYuvSize({uint32_t(r.width), uint32_t(r.height)})) n.result = kPianoDpuFlipSize;
  else if (r.rowBytes > 0xffff || r.rowBytes < r.width || r.rowBytes % kRowAlign || v.rowBytes1 > 0xffff ||
           v.rowBytes1 < r.width || v.rowBytes1 % kRowAlign) n.result = kPianoDpuFlipStride;
  else if (r.offset % kRowAlign || v.offset1 % kRowAlign) n.result = kPianoDpuFlipAlign;
  if (n.result != kPianoDpuFlipShown) return n;
  const uint64_t luma = (r.height - 1) * r.rowBytes + r.width, chroma = (r.height / 2 - 1) * v.rowBytes1 + r.width;
  if (r.offset > smmu::kSlotBytes || v.offset1 < r.offset + luma) {
    n.result = kPianoDpuFlipSize;
    return n;
  }
  n.bytes = (v.offset1 - r.offset) + chroma;
  if (v.offset1 > smmu::kSlotBytes || r.offset + n.bytes + 4096 > smmu::kSlotBytes - smmu::kGuardPages * 4096ull)
    n.result = kPianoDpuFlipSize;
  return n;
}

// The boot loader's translation of the splash, walked every 2 MiB and at its last page (a bank with translation on is taken over
// only when it maps the boot framebuffer to itself: the switch through "off" then changes nothing on the panel).
template <class Load64>
bool splashIdentity(const SmmuBank &b, Load64 load64, unsigned *walks, uint64_t *badIova)
{
  *walks = 0;
  for (uint64_t at = kSplash;; at += 0x200000) {
    const uint64_t iova = at < kSplash + kSplashBytes ? at : kSplash + kSplashBytes - 0x1000;
    const Walk w = walk(b, iova, load64);
    ++*walks;
    if (!w.ok || w.pa != iova) {
      *badIova = iova;
      return false;
    }
    if (at >= kSplash + kSplashBytes) return true;
  }
}

// --------------------------------------------------------------------------------------------------------------- the engine
struct Config {
  bool irq = true;            // piano-dpu-irq: the vsync interrupt (else CTL_FLUSH polled every ~1 ms)
  bool directScanout = false;
  bool scaler = false;
  // MM0 bandwidth for a video's or a larger scaled desktop's fetch (docs/drivers/dpu.md, increment 2): hz is the panel's refresh, kbps
  // what to add on top of the base vote (0: back to the base vote alone). True when the vote is acknowledged. Null: no vote (the host
  // rigs without one).
  bool (*videoVote)(uint32_t hz, uint32_t kbps) = nullptr;
  uint32_t flush = 0;         // piano-dpu-flush: a CTL_FLUSH mask instead of the pipes' bits (0)
  bool underrun = true;       // piano-dpu-underrun: an underrun reverts
  uint32_t latchMs = 50;      // piano-dpu-latch: the latch timeout
  uint32_t watchS = 10;       // piano-dpu-watch: the fault/underrun check while a surface is shown (0 off)
  uint32_t summaryS = 60;     // the rate-limited summary line
  uint32_t detailFlips = 8;   // flips logged one by one
  uint32_t cadenceS = 0;      // piano-dpu-cadence=S (default 0 off): a "cadence N:" line every S s of flips (DpuCadence.h)
  bool latch2Stage = false;   // piano-dpu-latch-2stage=1: adaptive polling when the vsync IRQ is unavailable
  // The external output scans (DpuFlip.cpp): its frames and the panel's share the bank, so several faults at once name no one read.
  bool (*dpHoldsScanout)() = nullptr;
  // A frame the hardware did not take (Recovery below; fixed policy, not a boot argument). missStreak drops in a row, the last one
  // within missWindowMs of the first, give flips up: the boot framebuffer back, copies, until a flip latches again. That flip is
  // let through rearmMs after the give-up, the delay doubling after each one that drops; rearmTries dropped re-arm flips, or the
  // (rearms + 1)-th give-up of the boot, end flips for the boot.
  uint32_t missStreak = 8, missWindowMs = 2000, rearmMs = 1000, rearmTries = 3, rearms = 3;
};

enum class State : uint8_t { off, ready, failed };

// A latch that did not come costs its frame, not the boot. The policy's state lives here (the counts are Stats'); the Flipper
// holds the register side.
struct Recovery {
  uint32_t streak = 0;         // drops in a row (no clean latch between them)
  uint64_t streakStartUs = 0;  // the streak's first drop: a drop later than missWindowMs after it starts a new streak
  uint32_t gaveUp = 0;         // the times this boot gave flips up (cfg.rearms bounds it)
  uint32_t probes = 0;         // re-arm flips of the current give-up that dropped (cfg.rearmTries bounds them)
  uint64_t silentSinceUs = 0;  // 0: serving. Else when copies began, or when the last re-arm flip dropped
  uint32_t held = 0;           // bit per base window: an address a flush that did not latch may still take (kept mapped until a
                               // latch of the base pipes comes)
  int cursorHeld = -1;         // a cursor window the same way (-1: none)
  bool suspended() const { return silentSinceUs != 0; }
};

// One more drop at now. True when the streak is long enough to give flips up. A limit below 1 counts as 1.
inline bool trouble(Recovery &r, uint64_t now, uint32_t limit, uint32_t windowMs)
{
  if (!r.streak || now - r.streakStartUs > uint64_t(windowMs) * 1000) {
    r.streak = 0;
    r.streakStartUs = now;
  }
  return ++r.streak >= (limit ? limit : 1u);
}

// The quiet time before a suspended engine lets a request through again: rearmMs, doubled per re-arm flip that dropped (at most
// 32 times).
inline uint64_t rearmWaitUs(uint32_t rearmMs, uint32_t probes)
{
  return uint64_t(rearmMs) * 1000 << (probes < 5 ? probes : 5u);
}

struct Latch {
  bool ok = false;
  bool readback = false;   // not a missed latch: a programmed word did not read back (the registers' state is not known)
  bool acceptedFrame = false;
  bool flushed = false;    // CTL_FLUSH was written: from here on a frame start can take the program
  uint32_t us = 0, irqs = 0, slices = 0, flush = 0;
  uint32_t mask = 0;       // the CTL_FLUSH bits this flush wrote (the base plan's, the cursor's, or both)
  uint32_t frame = 0;      // INTF1's FRAME_COUNT at the latch as observed (0: no flush went out)
  uint64_t latchTimeAbs = 0, latchSeq = 0;

  void publish(PianoDpuFlipRequest &request) const
  {
    request.latchFrame = frame;
    request.latchTimeAbs = ok ? latchTimeAbs : 0;
    request.latchSeq = ok ? latchSeq : 0;
  }
};
static_assert(kPianoDpuCursorPipeFlush == overlay::kCursorFlush, "the client's cursor pipe flush bit is DMA4's (DpuHw.h kPipes)");

struct PresentTiming {
  static constexpr uint64_t kFenceUpperUs[] = {100, 250, 500, 1000, 2000, 4000, 8000};
  uint64_t fenceToFlush[8]{}, late[5]{}, latchTimeouts = 0;
  uint64_t observedUs = 0;
  bool pending = false;

  void flush(uint64_t now)
  {
    pending = false;
    if (!observedUs || observedUs > now) return;
    const uint64_t elapsed = now - observedUs;
    unsigned bin = 0;
    while (bin < sizeof kFenceUpperUs / sizeof *kFenceUpperUs && elapsed >= kFenceUpperUs[bin])
      ++bin;
    __atomic_fetch_add(&fenceToFlush[bin], 1, __ATOMIC_RELAXED);
  }

  void latch(const Latch &l, uint32_t before)
  {
    if (!l.ok && !l.acceptedFrame) {
      __atomic_fetch_add(&latchTimeouts, 1, __ATOMIC_RELAXED);
      return;
    }
    const uint32_t edges = l.frame - before;
    if (edges >= 0x80000000u) return;   // counter reset, rather than 32-bit wrap
    const unsigned bin = edges <= 1 ? 0 : edges >= 5 ? 4 : edges - 1;
    __atomic_fetch_add(&late[bin], 1, __ATOMIC_RELAXED);
  }
};

// How the waits of waitDirectLatch ended and why a look at a taken flush was not enough (machdep.piano_dpu_present_timing).
struct EdgeCounters {
  enum No : unsigned { noLines, unarmed, left, right, pair, kNos };
  uint64_t atOnce = 0, another = 0, late = 0, no[kNos]{};
  uint64_t lines = 0, steps = 0;   // the last no: INTF1's reading in the high half, INTF2's in the low one

  static void add(uint64_t &counter) { __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED); }
  void begin(bool armed) { if (!armed) add(late); }
  void end(bool again) { add(again ? another : atOnce); }
  void refuse(No why, uint32_t a, uint32_t b, uint32_t da, uint32_t db)
  {
    add(no[why]);
    __atomic_store_n(&lines, uint64_t(a) << 32 | b, __ATOMIC_RELAXED);
    __atomic_store_n(&steps, uint64_t(da) << 32 | db, __ATOMIC_RELAXED);
  }
};

// piano-dpu-cadence: what a period of flips showed (the 120 Hz analysis, private notes GPU-120.md: the interval between two latched
// flips of new surfaces is the presented cadence; the CPU part before the flush decides whether one period of 8.333 ms is enough).
struct Cadence {
  Hist interval, clean, latch, work, arrive;
  uint64_t lastLatchUs = 0, windowStartUs = 0, flips = 0, reshows = 0, gaps = 0, lines = 0;
  static constexpr uint64_t kGapUs = 100000;   // a longer interval is idle, not a cadence: counted, not in the histogram
  void reset(uint64_t now)
  {
    interval.clear();
    clean.clear();
    latch.clear();
    work.clear();
    arrive.clear();
    windowStartUs = now;
    flips = reshows = gaps = 0;
  }
};

struct Stats {
  uint64_t flips = 0, reshows = 0, toBoot = 0, maps = 0, evictions = 0, cleans = 0;
  uint64_t latchUs = 0, latchMaxUs = 0, mapUs = 0, cleanUs = 0, workUs = 0, copyUs = 0;
  uint64_t refused[kPianoDpuFlipResults] = {};
  uint64_t windowStartUs = 0, windowFlips = 0, windowRefused = 0;
  // cleanRenewed: a mapped window whose attributes changed (another generation); cleanCheckUs: the mode, the generation, the walk
  uint64_t cleanSkips = 0, cleanInits = 0, cleanRenewed = 0, cleanFailures = 0, cleanCheckUs = 0;
  uint64_t cleanFull = 0, cleanUnderruns = 0;
  uint64_t cleanReasons[unsigned(CleanReason::count)] = {};
  // Per-frame recovery (Recovery): frames dropped for a latch that did not come (cursorDrops of them the cursor's own requests),
  // frames that latched with an underrun and stayed, the settle attempts that latched and that did not, the give-ups and the re-arms.
  uint64_t dropped = 0, cursorDrops = 0, underrunFrames = 0, settled = 0, unsettled = 0, gaveUps = 0, rearmed = 0;
  // SMMU faults by the output whose window they were in (0 the panel, 1 the external display), checks that found a compressed frame's
  // decoder in error, and the new frames taken off for either.
  uint64_t faults[2] = {}, unclearFaults = 0, decodeErrors = 0, withdrawn = 0;
  // The cursor plane's route (Flipper::verifyRoute): the whole route read back, the base words read back after a flip of the same
  // program, and how many of either did not match.
  uint64_t routeVerified = 0, routeBaseChecks = 0, routeMismatches = 0;

  void recordCleanShown(CleanEpoch::Action action)
  {
    if (action == CleanEpoch::Action::skipped) ++cleanSkips;
    else if (action == CleanEpoch::Action::initialized) ++cleanInits;
    else if (action == CleanEpoch::Action::fallback) ++cleanFull;
  }

  template<class Line>
  void formatClean(Line line) const
  {
    const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    line("clean: shown %llu maps %llu evictions %llu passes %llu init %llu renewed %llu skip %llu failed %llu",
         n(flips + reshows), n(maps), n(evictions), n(cleans), n(cleanInits), n(cleanRenewed), n(cleanSkips), n(cleanFailures));
    const auto reason = [&](CleanReason r) { return n(cleanReasons[unsigned(r)]); };
    line("clean: fallback handoff %llu unknown-mode %llu mode %llu generation %llu attrs %llu backing %llu init-clean %llu",
         reason(CleanReason::handoff), reason(CleanReason::unknownMode), reason(CleanReason::mode), reason(CleanReason::generation),
         reason(CleanReason::attributes), reason(CleanReason::backing), reason(CleanReason::initialClean));
    line("clean: pixel-us %llu check-us %llu", n(cleanUs), n(cleanCheckUs));
  }

  template<class Line>
  void formatRoute(Line line) const
  {
    const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    line("cursor route: verified %llu after-flip %llu mismatched %llu", n(routeVerified), n(routeBaseChecks), n(routeMismatches));
  }

  // The per-frame recovery counters (Recovery): frames dropped for a latch that did not come, the cursor's own requests among
  // them; frames that latched with an underrun and stayed; whether the dropped frames' predecessors latched again (settled);
  // the give-ups and the re-arms.
  template<class Line>
  void formatRecovery(Line line, bool suspended, uint32_t probes) const
  {
    const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    line("recovery: dropped %llu frames (cursor %llu), underrun %llu frames stayed, settled %llu unsettled %llu; gave up %llu, "
         "re-armed %llu; %s%u",
         n(dropped), n(cursorDrops), n(underrunFrames), n(settled), n(unsettled), n(gaveUps), n(rearmed),
         suspended ? "suspended, re-arm tries spent " : "serving, re-arm tries spent ", probes);
    if (faults[0] || faults[1] || unclearFaults || decodeErrors)
      line("recovery: SMMU faults: panel %llu, external %llu, unclear %llu; UBWC decode errors %llu; %llu new frames taken off", n(faults[0]),
           n(faults[1]), n(unclearFaults), n(decodeErrors), n(withdrawn));
  }
};

struct CleanQualification {
  bool serving = false;
  uint32_t pendingUnderruns = 0;   // acknowledged by the IRQ, not yet consumed by the flip/watch path
};

struct CursorSnapshot {
  bool haveBank = false, haveMixers = false;
  unsigned bank = 0;
  uint32_t sctlr = 0, ttbrLo = 0, ttbrHi = 0, fsr = 0;
  uint32_t pipeActive = 0, fetchActive = 0;
  overlay::BlendStage base[2], cursor[2];
};

// The tallest desktop the pipes' scaler brings to the panel at this rate. A pipe puts out its half of the panel on every line of the
// frame, blank ones too, and takes proportionally more source rows a line when it shrinks the desktop: that is the core clock it needs
// (Linux dpu_plane.c _dpu_plane_calc_clk, whose atomic check refuses what the clock cannot carry). 144 Hz runs the core at 575 MHz, every
// other rate at 532 (DpuMdpClock.h). DpuFlip.cpp publishes it as piano-dpu-scale-rows-<Hz>, which piano-panel-rate and Piano Monitor
// read: the sizes a rate cannot carry are listed nowhere else.
constexpr uint32_t scaleRows(const Mode &m)
{
  const uint64_t have = m.hz == modes::kHighModeHz ? mdpclock::kHighMdpHz : mdpclock::kInheritedMdpHz;
  return uint32_t(have * kPanelHeight / (uint64_t(overlay::kSeam) * modeVtotal(m) * m.hz));
}
constexpr bool scalesPanelRows()
{
  for (const Mode &m : modes::kPanelModes)
    if (scaleRows(m) < kPanelHeight) return false;
  return true;
}
static_assert(scalesPanelRows(), "a desktop shorter than the panel still fills the panel's lines: the height alone would not decide");

template <class Hw>
class Flipper {
  bool presentationQuarantined = false;
  bool nativeCopyPending = false;
  uint64_t latchAnchorUs = 0;
  uint32_t latchAnchorClocks = 0;
  uint64_t latchCoarseSleeps = 0, latchFineSleeps = 0, latchCoarseOvershoots = 0;
  bool cursorDisplayOn = true, cursorStaged = false;
  overlay::CursorTarget cursorShown;
  Latch lastLatch;             // the flush present() answered last: a clear or display op reports its mask and frame (the flip trace)
  overlay::Plan cursorBase, cursorBaseBgra;
  struct YuvBase {
    bool on = false;
    overlay::Plan plan;          // the generated video plan (the geometry the readback compares), cursorBase carries the firmware's blend words
    scaler::YuvProgram pipe[2];
  } yuvBase;
  smmu::Slot cursorSlots[smmu::kCursorSlots];
  uint64_t cursorClock = 0, cursorBackingBytes[smmu::kCursorSlots]{};
  struct MixerBlank {
    uint64_t source, border;
    uint32_t selector, color0, color1;
  } savedMixer[2] = {};

 public:
  constexpr explicit Flipper(Hw &h) : hw(h) {}   // constant-initialized as a kernel global: no static constructor

  Hw &hw;
  Config cfg;
  PresentTiming presentTiming;
  EdgeCounters edgeCounters;
  uint64_t irqWaitTimeouts = 0, irqMissedEdges = 0;
  uint32_t framePeriodUs = 0;   // the running frame period when the idle refresh lowered the rate, else 0 (latchLimitUs)
  uint32_t measuredFramePeriodUs = 0;  // slower of the bonded links at the boot survey
  FlipPath path;
  State state = State::off;
  bool smmuOn = false;
  bool sharedContext = false; // the DP leaf tables are permanently linked
  smmu::BankPlan plan;
  smmu::MdssRoutes routes;
  smmu::BankRegs found;
  smmu::Tables tables;
  smmu::Slots slots;
  // The backing can remain reachable after a missed latch. Remember its
  // decoder program until the last such hold has retired.
  Target submitted[smmu::kSlots]{};
  uint64_t guardPa = 0;
  Target current;             // what the pipes fetch (latched); the boot framebuffer's from a toBootDropped on (bootPending)
  // toBoot's flush did not latch (toBootDropped): the registers hold the boot framebuffer's program, waiting for a frame start,
  // and the pipes until then the frame shown (slots.shown stays: that window is never a victim and stays watched). current is
  // the boot framebuffer's from here, as the caller holds it as shown and as the route checks read the registers: so a flip of
  // that surface is a flush, never a reshow of a frame that is not on the panel, and a settle writes the boot framebuffer's
  // program. Ends at the next latch through flushTo.
  bool bootPending = false;
  idle::Still<Flipper> still{*this};
  uint32_t intrEn = 0;        // TOP INTR_EN as this driver keeps it
  uint32_t baseEn = 0;        // bits enabled whenever we run (the underruns, when their status does not latch by itself)
  bool rawLatch = true;       // TOP INTR_STATUS latches the vsync with its enable off
  uint32_t foundIntrEn = 0;
  uint32_t mdssBefore = 0;    // MDSS HW_INTR_STATUS after the DPU's enables went off: another block holds the line when not 0
  const char *failure = nullptr;
  Stats st;
  Cadence cad;
  flipring::Ring ring;        // One record per latched new surface (DpuFlipRing.h); off without slots
  CleanEpoch cleanEpochs[smmu::kSlots];
  uint64_t backingBytes[smmu::kSlots] = {};
  // A direct window's mapping identity: the retained (surface, memory) keys plus what was listed and programmed, so a changed
  // backing (new pages, length, dimensions, format or modifier) is unmapped before that window is used again.
  struct DirectStamp {
    bool valid = false;
    uint64_t offset = 0, rowBytes = 0, width = 0, height = 0, length = 0;
    uint64_t modifier = 0, metaOffset = 0, metaStride = 0, metaBytes = 0, dataBytes = 0;
    uint64_t generation = 0;
    uint32_t format = 0, planes = 0;
    bool operator==(const DirectStamp &) const = default;
  };
  DirectStamp directStamp[smmu::kSlots];
  bool directShown = false, directUncertain = false, directFailed = false;
  bool directCounterVerified = false;
  uint32_t directFlush = 0;
  unsigned directStage = 0;
  scaler::Registers inheritedScaler[2];
  bool scalerSaved = false, scalerStaged = false, scalerRefusalLogged = false;
  bool videoNoted = false;           // the first video flip's register words were logged
  bool videoStaged = false;          // the pipes carry the NV12 video program: the BGRA words are restored by the next flip
  unsigned decoderTold = 0;
  bool ubwcStaged = false;           // UBWC may be active or pending until a linear restore latches
  uint32_t videoVotedKBps = 0;       // the video's or scaled desktop's fetch the MM0 vote holds now (0: the base vote alone)
  uint64_t *pages = nullptr;   // smmu::kWidePages entries, the caller's (80 KiB: not in the kext's __DATA, which the KC has little room for)
  // The cursor plane's route refusals by their first failing check (overlay::RouteRefusal): a check's first reason is noted once
  // with its words (noteRoute) and every refusal of that check is counted; the side or stage seen first names it.
  struct RouteCount {
    uint32_t reason = 0;   // 0: not refused by this check yet
    uint64_t count = 0;
  };
  RouteCount routeRefused[kPianoDpuRouteChecks] = {};
  // When the cursor's route was last read back (verifyRoute). routeEpoch counts what can change it, routeProven is the epoch it
  // matched in (0: not yet), baseMoved says a flip of the same program latched since. The epoch alone is written without the
  // transaction lock too: a slice's store with the flips paused, a DP store.
  uint64_t routeEpoch = 1, routeProven = 0;
  bool baseMoved = false;
  Recovery rec;               // a latch that did not come drops its frame (the safety section)
  uint32_t watchUnderruns = 0;  // the watch's checks in a row that found an underrun, a fault or a decode error
  uint32_t shownFaults = 0;     // SMMU faults and decode errors of the frame shown since the watch looked, or since it latched

  bool quarantined() const { return __atomic_load_n(&presentationQuarantined, __ATOMIC_ACQUIRE); }
  bool needsNativeCopy() const { return __atomic_load_n(&nativeCopyPending, __ATOMIC_ACQUIRE); }
  // The caller owns the transaction lock. Keep current/pending windows and
  // their pins in place until an external recovery can prove quiescence.
  void quarantine() { __atomic_store_n(&presentationQuarantined, true, __ATOMIC_RELEASE); }

  // A store that may have changed the route went out (after it, so that a check between the two is not taken for the new state).
  void routeChanged() { __atomic_fetch_add(&routeEpoch, 1, __ATOMIC_RELEASE); }

  void invalidateCleanEpochs()
  {
    for (auto &epoch : cleanEpochs) epoch = {};
  }

  void invalidateLatchAnchor()
  {
    if (cfg.latch2Stage) latchAnchorUs = 0;
  }

  // --------------------------------------------------------------------------------------------- the interrupt enables
  void writeEn(uint32_t v)
  {
    intrEn = v;
    hw.wr(kMdp + kTopIntrEn, v);
    hw.barrier();
  }
  void vsyncOn() { still.beginFlip(); }
  void vsyncOff() { still.endFlip(); }
  // Underrun bits since the last call (the raw status, and what the handler cleared), cleared.
  uint32_t underruns()
  {
    const uint32_t bits = (hw.rd(kMdp + kTopIntrStatus) | hw.takeIrqBits()) & kUnderrunBits;
    if (bits) {
      ++st.cleanUnderruns;
      hw.wr(kMdp + kTopIntrClear, bits);
    }
    return bits;
  }
  bool bankOwned()
  {
    if (!smmuOn || !routes.valid) return false;
    SmmuIo io{hw};
    for (const auto &route : routes.stream)
      if ((route.s2cr & 0xffu) != plan.bank || io.rd(smmu::smrOffset(route.group)) != route.smr ||
          io.rd(smmu::s2crOffset(route.group)) != route.s2cr) return false;
    return io.rd(smmu::cbarOffset(plan.bank)) == plan.cbar && io.rd(smmu::cba2rOffset(plan.bank)) == plan.cba2r &&
           smmu::bankMatches(smmu::readBank(io, plan.cb), smmu::wantRegs(plan, found, tables.pa));
  }

  // Only on fault paths. A new overlapping stream match would make FAR
  // ambiguous even when the original two SMR words have not changed.
  bool unambiguousBank()
  {
    if (!bankOwned()) return false;
    for (unsigned group = 0; group < routes.groups; ++group) {
      const uint32_t smr = hw.smmuRd(smmu::smrOffset(group));
      if (!(smr & 0x80000000u)) continue;
      for (unsigned i = 0; i < 2; ++i)
        if (group != routes.stream[i].group && smrCovers(smr, uint16_t(kStreamDpu | (2 * i)))) return false;
    }
    return true;
  }

  // A recorded fault and the output it belongs to. unclear: not one output's terminated read. The syndrome holds the first access;
  // MULTI says more followed. The panel's alone when the external output does not scan, else nobody can say whose they were.
  enum class FaultOwner : uint8_t { none, panel, external, unclear };
  struct Fault {
    uint32_t status = 0, address = 0, high = 0, syndrome = 0;
    FaultOwner owner = FaultOwner::none;
  };
  Fault fault()
  {
    Fault f;
    f.status = fsr();
    if (!(f.status & smmu::kFsrFaults)) return f;
    f.address = hw.smmuRd(plan.cb + smmu::kFarLo);
    f.high = hw.smmuRd(plan.cb + smmu::kFarHi);
    f.syndrome = hw.smmuRd(plan.cb + smmu::kFsynr0);
    f.owner = FaultOwner::unclear;
    if (f.high || (f.syndrome & smmu::kFsynr0Write) ||
        (f.status & smmu::kFsrFaults & ~(smmu::kFsrUnmapped | smmu::kFsrMulti)) || !unambiguousBank()) return f;
    const bool external = sharedContext && external::externalIova(f.address);
    if ((f.status & smmu::kFsrMulti) && (external || (cfg.dpHoldsScanout && cfg.dpHoldsScanout()))) return f;
    if (external) f.owner = FaultOwner::external;
    else if (smmu::windowAt(f.address) >= 0) f.owner = FaultOwner::panel;
    return f;
  }
  // Told, counted for its output and cleared (Linux arm_smmu_context_fault). A fault that joined since the read is the same burst.
  void chargeFault(const Fault &f, const char *what)
  {
    shownFaults += f.owner == FaultOwner::panel;
    uint64_t &count = f.owner == FaultOwner::unclear ? st.unclearFaults : st.faults[f.owner == FaultOwner::external];
    if (++count <= 8 || count % 1000 == 0) noteFault(f, what);
    hw.withTlbLock([&] {
      SmmuIo io{hw};
      smmu::clearFault(io, plan.cb);
      hw.barrier();
    });
  }
  void noteFault(const Fault &f, const char *what)
  {
    hw.note("SMMU fault %s: fsr %08x far %08x%08x fsynr0 %08x, %s", what, f.status, f.high, f.address, f.syndrome,
            f.owner == FaultOwner::panel ? "the panel's" : f.owner == FaultOwner::external ? "the external output's" : "owner unclear");
  }
  // A fault recorded by now is charged to its output, whose frame stays. except: a window whose fault is the caller's to act on. False:
  // such a fault, or an unclear one, still recorded.
  bool settleFault(const char *what, int except = -1)
  {
    const Fault f = fault();
    if (f.owner == FaultOwner::none) return true;
    if (f.owner == FaultOwner::unclear || (f.owner == FaultOwner::panel && smmu::windowAt(f.address) == except)) {
      noteFault(f, what);
      return false;
    }
    chargeFault(f, what);
    return true;
  }
  // A stalled request, MULTI, a write, or a syndrome that changes while sampling cannot be assigned to one scanout read.
  struct ReadFault {
    uint32_t address, syndrome;
  };
  static constexpr uint32_t translation = 1u << 1;
  bool singleRead(ReadFault &out)
  {
    if (!unambiguousBank() || hw.smmuRd(plan.cb + smmu::kFsr) != translation) return false;
    out = {hw.smmuRd(plan.cb + smmu::kFarLo), hw.smmuRd(plan.cb + smmu::kFsynr0)};
    return !(out.syndrome & (1u << 4)) && !hw.smmuRd(plan.cb + smmu::kFarHi) &&
           hw.smmuRd(plan.cb + smmu::kFsr) == translation;
  }
  uint32_t fsr()
  {
    if (!smmuOn) return 0;
    const uint32_t status = hw.smmuRd(plan.cb + smmu::kFsr);
    ReadFault fault;
    if (sharedContext && status == translation && singleRead(fault) && external::externalIova(fault.address))
      return 0; // the external output's: it counts and clears it (DpuExternal.h)
    return status;
  }
  // The external output's question before it maps or shows a frame (DpuFlip.cpp dpDmaHealth). A fault of either output has cost its
  // frame; the bank goes on for both.
  bool externalHealthy()
  {
    return state == State::ready && !quarantined() && sharedContext && bankOwned() && settleFault("seen by the external output");
  }
  uint32_t intf(unsigned link, uint32_t reg)
  {
    return hw.rd(kMdp + kIntfBase + link * kIntfStride + reg);
  }
  uint32_t frames() { return intf(1, kIntfFrameCount); }

  // The bonded DSI pair as the direct paths need it (the cursor plane, the direct lease, the RGB scaler): the boot path's CTL drives
  // INTF1 and INTF2 with INTF2 following INTF1, both links carry the same timing and their line counters are within 12 lines. why
  // (optional) receives the first failing word with the word the check wanted.
  static constexpr unsigned kBondedLines = 12;
  bool bondedDirect(overlay::RouteRefusal *why = nullptr)
  {
    const auto fail = [&](uint32_t read, uint32_t expected) {
      if (why) *why = {PianoDpuRouteCheck::bond, 0, 0, read, expected};
      return false;
    };
    const uint64_t ctl = kMdp + kCtlBase + unsigned(path.ctl) * kCtlStride;
    const uint32_t active = hw.rd(ctl + kCtlIntfActive), master = hw.rd(ctl + kCtlIntfMaster);
    if (active != 6) return fail(active, 6);
    if (master != 2) return fail(master, 2);
    const unsigned h = intf(1, kIntfHsyncCtl) >> 16, h2 = intf(2, kIntfHsyncCtl) >> 16;
    const unsigned period = intf(1, kIntfVsyncPeriod), period2 = intf(2, kIntfVsyncPeriod);
    const uint32_t en = intf(1, kIntfEn) & intf(2, kIntfEn);
    if (!h || h != h2) return fail(h2, h);
    if (period != period2) return fail(period2, period);
    if (period % h) return fail(period, h);
    if (!(en & 1u)) return fail(en, 1);
    // AVR leaves VSYNC_PERIOD_F0 at the selected timing. Its porch
    // can carry both counters past that period during cursor admission.
    const unsigned total = (still.longFrame() ? idle::kStillClocks : period) / h;
    // A line counter reads 0..total inclusive: at the frame boundary it reads total (live pad1 2026-12-13: "bond: read 00000906
    // expected 00000906", 316 cursor refusals, each a forced copy and a visible cursor flash). total is line 0 of the next frame.
    const unsigned ra = intf(1, kIntfLineCount), rb = intf(2, kIntfLineCount);
    if (!(total > kPanelHeight && ra <= total && rb <= total)) return fail(ra > total ? ra : rb, total);
    const unsigned a = ra % total, b = rb % total;
    const unsigned phase = a >= b ? a - b : b - a;
    if (phase <= kBondedLines || total - phase <= kBondedLines) return true;
    // The pair's counters advance one line every ~3.6 µs at 120 Hz, so one slow read pair (cpuidle
    // and cpufreq ramps, DDR vote transitions, SMMU-MMIO back-pressure) can stretch the gap between
    // these two reads past a few line times and tip the phase over the bound once. Like the
    // counter-stability double-read in DpuPanel.h, re-read the pair and refuse only if the second
    // sample is out of step too — the real lockstep bound is unchanged.
    const unsigned ra2 = intf(1, kIntfLineCount), rb2 = intf(2, kIntfLineCount);
    if (ra2 > total || rb2 > total) return fail(ra2 > total ? ra2 : rb2, total);
    const unsigned a2 = ra2 % total, b2 = rb2 % total;
    const unsigned phase2 = a2 >= b2 ? a2 - b2 : b2 - a2;
    if (phase2 <= kBondedLines || total - phase2 <= kBondedLines) return true;
    return fail(b2, a2);
  }

  // ------------------------------------------------------------------------------------------------- program and latch
  // The scaler snapshot includes two words that also belong to the RGB fetch program.
  scaler::Registers rgbScalerWords(unsigned side, scaler::Registers words, bool ubwc) const
  {
    const auto &p = path.pipe[side];
    for (unsigned i = 0; i < scaler::kRegisterCount; ++i) {
      if (scaler::kRegisters[i] == kOpMode) words.value[i] = (p.opMode & ~kOpBwcEnable) | (ubwc ? kOpBwcEnable : 0);
      if (scaler::kRegisters[i] == kSrcXy) words.value[i] = ubwc ? p.ubwcSrcXy() : p.srcXy;
    }
    return words;
  }

  // The fullscreen video's plan and the program of each base pipe for target t (false: no plan at the surveyed base stage).
  bool videoPrograms(const Target &t, overlay::Plan &plan, scaler::YuvProgram (&program)[2]) const
  {
    if (!cursorBase.ok) return false;
    plan = overlay::makeVideoPlan({true, cursorBase.baseStage}, t.video);
    if (!plan.ok) return false;
    const scaler::Nv12Planes planes{{t.base, t.base1}, {t.stride, t.stride1}};
    for (unsigned side = 0; side < 2; ++side)
      program[side] = scaler::yuv(plan.base[side], path.pipe[side].opMode, planes, t.matrix);
    return true;
  }
  void programVideo(const Target &t)
  {
    overlay::Plan plan;
    scaler::YuvProgram program[2];
    if (!videoPrograms(t, plan, program)) return;   // requestVideo qualified the plan before any flush
    for (unsigned side = 0; side < 2; ++side) scaler::writeYuv(hw, side, program[side]);
    videoStaged = true;
  }
  // Back from the video to the BGRA base: colour conversion off first, the surveyed unpack pattern, the inherited QSEED/OP_MODE words;
  // programFrame then writes the BGRA address, pitch and format in the same flush.
  void leaveVideo()
  {
    for (unsigned side = 0; side < 2; ++side) {
      const uint64_t b = kMdp + kPipes[path.pipe[side].pipe].base;
      hw.wr(b + scaler::kCscOpMode, 0);
      hw.wr(b + kUnpack, path.pipe[side].unpack);
      scaler::write(hw, side, inheritedScaler[side]);
      // The video's plane-1 address goes back to 0 like Linux's packed-RGB program; programFrame writes the whole YSTRIDE0 word (the plane-1
      // pitch half returns to the inherited value there) and, for a multirect pipe, SRC1 itself.
      if (!path.pipe[side].multirect) hw.wr(b + kSrc1Addr, 0);
    }
  }
  // The decoder on, and with a scaled desktop the scaler's own pixel extension too: the two are one word.
  static uint32_t ubwcOpMode(const PipeState &p, const Target &t)
  {
    return p.opMode | kOpBwcEnable | (t.scale.scaled() ? scaler::kPixelExtensionOverride : 0u);
  }
  void programFrame(const Target &t)
  {
    if (ubwcStaged && !t.ubwc) {
      for (unsigned i = 0; i < path.count; ++i) {
        const PipeState &ps = path.pipe[i];
        const uint64_t b = kMdp + kPipes[ps.pipe].base;
        hw.wr(b + kOpMode, ps.opMode & ~kOpBwcEnable);
        hw.wr(b + kUnpack, ps.unpack);
        hw.wr(b + kUbwcStatic, ps.ubwcStatic);
        hw.wr(b + kSrc2Addr, ps.addr2);
        hw.wr(b + kYStride1, ps.ystride1);
        if (ps.offset[0]) hw.wr(b + kSrcXy, ps.srcXy);
      }
    }
    if (t.video.scaled()) {
      programVideo(t);
      return;
    }
    if (videoStaged) leaveVideo();
    if (t.scale.scaled() || scalerStaged) {
      for (unsigned side = 0; side < 2; ++side) {
        const auto words = t.scale.scaled() ? scaler::rgb(side, t.scale, path.pipe[side].opMode)
                                            : inheritedScaler[side];
        // The filter's memory keeps its words from one frame to the next. They go in again with every other size, and after a frame
        // that did not latch.
        if (t.scale.scaled() && !(t.scale == current.scale))
          scaler::writeFilter([&](uint32_t offset, uint32_t word) { hw.wr(kMdp + kPipes[side].base + offset, word); });
        scaler::write(hw, side, words);
      }
      scalerStaged = true;
    }
    if (t.ubwc) ubwcStaged = true;
    for (unsigned i = 0; i < path.count; ++i) {
      const PipeState &ps = path.pipe[i];
      const uint64_t b = kMdp + kPipes[ps.pipe].base;
      if (t.ubwc) {
        // Both split mixers' pipes use the same plane bases. Convert any inherited linear
        // address displacement to source coordinates so the decoder sees the full tile layout.
        if (ps.offset[0]) hw.wr(b + kSrcXy, ps.ubwcSrcXy());
        hw.wr(b + kSrc0Addr, t.base);
        hw.wr(b + kSrc2Addr, t.base1);
        hw.wr(b + kYStride0, t.stride);
        hw.wr(b + kYStride1, t.stride1);
        hw.wr(b + kUnpack, kTileUnpack);
        hw.wr(b + kFetchConfig, kFetchConfigUbwc);
        hw.wr(b + kSrcFormat, ps.ubwcFormat());
        hw.wr(b + kOpMode, ubwcOpMode(ps, t));
        hw.wr(b + kUbwcStatic, kUbwcStaticRgb);
        // A status left by the boot loader or an earlier compressed frame would otherwise be read as this frame's decode error.
        hw.wr(b + kUbwcError, kUbwcErrorClear);
        continue;
      }
      hw.wr(b + kSrc0Addr, rectAddress(ps.offset[0], t));
      if (ps.multirect) hw.wr(b + kSrc1Addr, rectAddress(ps.offset[1], t));
      hw.wr(b + kYStride0, ps.multirect ? t.stride << 16 | t.stride : (ps.ystride0 & 0xffff0000u) | t.stride);
      const uint32_t clear = t.surface && path.alpha ? kFormatAlphaEnable : 0;
      hw.wr(b + kSrcFormat, ps.format[0] & ~clear);
      if (ps.multirect) hw.wr(b + kSrcFormatRec1, ps.format[1] & ~clear);
    }
  }
  static uint32_t intfFramePeriodUs(uint32_t clocks)
  {
    const uint64_t us = (uint64_t(clocks) * 1000000 + modes::kPixelClockHz / 2) / modes::kPixelClockHz;
    return us >= 1000000 / modes::kHighModeHz && us <= 1000000 / modes::kFamilyMinHz ? uint32_t(us) : 0;
  }

  uint32_t latchIrqWaitUs()
  {
    if (!hw.irqLive()) return 0;
    const uint32_t live = intfFramePeriodUs(still.longFrame() ? idle::kStillClocks : intf(1, kIntfVsyncPeriod));
    const uint32_t period = live ? live : framePeriodUs ? framePeriodUs : measuredFramePeriodUs;
    // Allow a full frame and time for interrupt delivery. The latch deadline
    // can still end this wait early, with no evidence against the IRQ.
    return period ? period + 1000 : 10000;
  }

  void waitLatchSlice(Latch &l, uint64_t remaining, uint32_t irqWait)
  {
    const bool live = irqWait && hw.irqLive();
    const uint32_t cap = live ? irqWait : 10000;
    const uint32_t wait = remaining < cap ? uint32_t(remaining) : cap;
    const bool verifyIrq = live && wait == irqWait;
    const uint32_t frame = verifyIrq ? frames() : 0;
    const uint64_t before = verifyIrq ? hw.nowUs() : 0;
    ++l.slices;
    if (hw.waitVsync(wait)) {
      ++l.irqs;
      hw.irqDelivered();
    } else if (verifyIrq && hw.irqLive() && hw.nowUs() - before >= irqWait) {
      __atomic_fetch_add(&irqWaitTimeouts, 1, __ATOMIC_RELAXED);
      const uint32_t edges = frames() - frame;
      if (edges && edges < 0x80000000u) {
        __atomic_fetch_add(&irqMissedEdges, 1, __ATOMIC_RELAXED);
        hw.irqMiss();
      }
    }
  }

  struct LatchPoll {
    uint32_t clocks = 0, periodUs = 0, frame = 0;
    uint64_t beforeUs = 0;
    bool coarse = false;
  };

  LatchPoll latchPoll()
  {
    if (!cfg.latch2Stage || state != State::ready || hw.irqLive()) return {};
    // On piano the live INTF1 period is in clocks at the fixed DPU timing
    // rate (DpuHw.h and DpuModes.h). It also covers fixed and VFP mode changes
    // when the boot survey or the idle timeout's framePeriodUs is out of date.
    const uint32_t clocks = intf(1, kIntfVsyncPeriod);
    const uint32_t periodUs = intfFramePeriodUs(clocks);
    if (!periodUs || !(intf(1, kIntfEn) & 1) || (intf(1, kIntfCountEn) & 3) != 3)
      return {};
    return {clocks, periodUs};
  }

  void waitLatchPoll(Latch &l, LatchPoll &poll, uint64_t now, uint64_t remaining)
  {
    const uint32_t coarse = !l.slices && poll.clocks == latchAnchorClocks
                                ? coarseLatchDelayUs(poll.periodUs, latchAnchorUs, now) : 0;
    // If the original latch deadline comes first, poll finely up to it.
    poll.coarse = coarse && coarse < remaining;
    const uint32_t delay = poll.coarse ? coarse : kLatchPollUs;
    poll.beforeUs = now;
    poll.frame = frames();
    ++l.slices;
    if (poll.coarse) ++latchCoarseSleeps;
    else ++latchFineSleeps;
    hw.sleepLatchPollUs(delay < remaining ? delay : uint32_t(remaining));
  }

  void finishLatchPoll(const LatchPoll &poll, uint64_t now, bool late)
  {
    if (late || poll.coarse) {
      invalidateLatchAnchor();
      if (!late) ++latchCoarseOvershoots;
    } else if (now - poll.beforeUs <= kLatchLeadUs && uint32_t(frames() - poll.frame) == 1) {
      // CTL accepted the flip and INTF1 advanced during a short fine wait.
      // A delayed wake or a clear within the same frame cannot train phase.
      latchAnchorUs = now;
      latchAnchorClocks = poll.clocks;
    }
  }

  // The latch timeout: piano-dpu-latch, or two frames of the running rate when the idle refresh (DpuIdle.h) stretched the frame
  // past it (a 20 Hz frame is 50 ms, the default timeout). framePeriodUs is written under the transaction lock, by the slices.
  uint64_t latchLimitUs() const
  {
    const uint64_t configured = uint64_t(cfg.latchMs) * 1000, frames = 2ull * framePeriodUs + 2000;
    const uint64_t limit = framePeriodUs && frames > configured ? frames : configured;
    const uint64_t longLimit = 2ull * ((1000000u + idle::kStillHz - 1) / idle::kStillHz) + 2000;
    return still.longFrame() && limit < longLimit ? longLimit : limit;
  }
  // A bonded drain can span another edge. Keep the interrupt of CTL
  // acceptance, and never reuse a previous frame's timestamp on a poll.
  void captureEdge(Latch &l, uint64_t beforeSeq)
  {
    const uint64_t seq = hw.lastVsyncSeq();
    if (seq != beforeSeq) {
      l.latchTimeAbs = hw.lastVsyncAbs();
      l.latchSeq = seq;
    }
  }
  Latch waitLatch(uint32_t flush, uint64_t beforeSeq = 0)
  {
    Latch l;
    const uint64_t t0 = hw.nowUs(), limit = latchLimitUs();
    const uint32_t irqWait = latchIrqWaitUs();
    LatchPoll poll = latchPoll();
    for (;;) {
      l.flush = hw.rd(path.flushPa());
      const uint64_t dt = hw.nowUs() - t0;
      l.us = uint32_t(dt);
      if (!(l.flush & flush)) {
        if (poll.clocks && l.slices) finishLatchPoll(poll, t0 + dt, dt >= limit);
        captureEdge(l, beforeSeq);
        l.ok = true;
        return l;
      }
      if (dt >= limit) {
        if (poll.clocks) invalidateLatchAnchor();
        return l;
      }
      if (poll.clocks) waitLatchPoll(l, poll, t0 + dt, limit - dt);
      else waitLatchSlice(l, limit - dt, irqWait);
    }
  }
  uint64_t scalerLatchLimitUs() const
  {
    // Acceptance can take one frame and a drain that needs its own edge another.
    constexpr uint32_t inheritedUs = (1000000u + modes::kInheritedModeHz - 1) / modes::kInheritedModeHz;
    const uint32_t measured = measuredFramePeriodUs > inheritedUs ? measuredFramePeriodUs : inheritedUs;
    const uint64_t frames = 2ull * (framePeriodUs > measured ? framePeriodUs + 1 : measured) + 2000;
    const uint64_t configured = latchLimitUs();
    return frames > configured ? frames : configured;
  }
  // W-203: whether both links have left the frame before a flush. CTL takes a flush at INTF1's programmable fetch start, 67 lines
  // before the end of a frame, and raises the vsync interrupt there; FRAME_COUNT moves only when the lines wrap (tablet, 2026-12-01:
  // 3961 of 3995 latches read an unmoved counter, at lines 2246 to 2278). The last line of a picture lies before that start. So a link
  // has left the old picture when it is past its fetch start, whatever its counter says.
  // armed: after the flush write both links were seen ahead of their fetch start. The flush was then pending for the whole of the
  // next fetch on both, wherever in it the hardware takes the program.
  struct EdgeProof {
    bool armed = false;
    unsigned fetch = 0;   // the line both links begin to read the next frame in; 0: this timing has no such line
    uint32_t frame[2] = {};
    bool ahead(unsigned line) const { return line + kBondedLines < fetch; }
    // The lines just before the fetch start prove nothing in any frame: the other link may have taken the program there already.
    bool passed(unsigned link, unsigned line, uint32_t count) const { return line > fetch || (count != frame[link] && ahead(line)); }
  };
  static constexpr uint32_t kEdgeLineUs = 50;   // kBondedLines at 120 Hz are 43 us
  EdgeProof edgeProof()
  {
    EdgeProof p;
    const unsigned h = intf(1, kIntfHsyncCtl) >> 16, period = intf(1, kIntfVsyncPeriod);
    if (still.longFrame() || !h || period % h) return p;
    unsigned start[2];
    for (unsigned link = 0; link < 2; ++link)
      start[link] = intf(link + 1, kIntfConfig) & modes::kIntfConfigProgFetchEn ? intf(link + 1, kIntfProgFetch) / h : period / h;
    if (start[0] != start[1] || start[0] > period / h) return p;
    p.fetch = start[0];
    const unsigned a = intf(1, kIntfLineCount), b = intf(2, kIntfLineCount);
    p.armed = p.ahead(a) && p.ahead(b);
    p.frame[0] = frames();
    p.frame[1] = intf(2, kIntfFrameCount);
    return p;
  }
  // CTL_FLUSH reads 0: are both links past the edge that took it? soon (only with a no): the answer is a few lines away.
  bool edgeProven(const EdgeProof &p, uint32_t left, uint32_t right, bool &soon)
  {
    soon = false;
    const unsigned a = intf(1, kIntfLineCount), b = intf(2, kIntfLineCount);
    EdgeCounters::No no = EdgeCounters::noLines;
    if (p.fetch && !p.armed) no = EdgeCounters::unarmed;
    else if (p.armed) {
      const bool first = p.passed(0, a, left), second = p.passed(1, b, right);
      if (first && second) {
        if (bondedDirect()) return true;
        no = EdgeCounters::pair;
      } else {
        no = first ? EdgeCounters::right : EdgeCounters::left;
        const auto close = [&](unsigned line) { return !p.ahead(line) || line <= 2 * kBondedLines; };
        soon = close(a) || close(b);
      }
    }
    edgeCounters.refuse(no, a, b, left - p.frame[0], right - p.frame[1]);
    return false;
  }
  // The wait of a flush that ends a lease or replaces a cursor glyph: until no pipe can still read the frame before it (edgeProof).
  // A flush written in the lines from just before the fetch start to the end of the frame is armed at the next frame's first lines.
  // Only a timing without lines to go by (a long still frame) counts one more edge on both links after the acceptance.
  Latch waitDirectLatch(uint64_t limit, uint64_t beforeSeq = 0)
  {
    Latch l;
    const uint64_t start = hw.nowUs();
    EdgeProof proof = edgeProof();
    edgeCounters.begin(proof.armed);
    const uint32_t irqWait = latchIrqWaitUs();
    LatchPoll poll = latchPoll();
    bool accepted = false, again = false;
    uint32_t left = 0, right = 0;
    for (;;) {
      if (!proof.armed) proof = edgeProof();
      bool soon = false;
      l.flush = hw.rd(path.flushPa());
      const uint64_t now = hw.nowUs();
      l.us = uint32_t(now - start);
      if (!l.flush) {
        const uint32_t a = frames(), b = intf(2, kIntfFrameCount);
        if (!accepted) {
          if (poll.clocks && l.slices) finishLatchPoll(poll, now, now - start >= limit);
          left = a;
          right = b;
          accepted = true;
          captureEdge(l, beforeSeq);
          l.frame = a;   // the acceptance edge, including counter wrap through zero
          l.acceptedFrame = true;
        }
        const uint32_t da = a - left, db = b - right;
        if ((!proof.fetch && da && da == db && bondedDirect()) || edgeProven(proof, a, b, soon)) {
          edgeCounters.end(again);
          l.ok = true;
          return l;
        }
      }
      if (l.us >= limit) {
        if (poll.clocks) invalidateLatchAnchor();
        return l;
      }
      if (soon || (proof.fetch && !proof.armed)) {
        const uint64_t rest = limit - l.us;
        ++l.slices;
        hw.sleepLatchPollUs(rest < kEdgeLineUs ? uint32_t(rest) : kEdgeLineUs);
      } else if (poll.clocks && !accepted) waitLatchPoll(l, poll, now, limit - l.us);
      else {
        again |= accepted;
        waitLatchSlice(l, limit - l.us, irqWait);
      }
    }
  }

  // One flush to t with the vsync interrupt on for it. current follows only a latch.
  Latch flushTo(const Target &t, uint32_t flush = 0, const overlay::CursorTarget *cursor = nullptr,
                PianoDpuCursorResult *cursorResult = nullptr, bool flushCursor = false)
  {
    const bool requireFrame = flush != 0;  // the direct lease retires only at a frame boundary
    if (!flush) flush = path.flushMask;
    Latch l = present(&t, flush, requireFrame, cursor, cursorResult, flushCursor);
    if (l.ok && t.ubwc) {
      for (unsigned i = 0; i < path.count; ++i) {
        const auto &pipe = path.pipe[i];
        const uint64_t b = kMdp + kPipes[pipe.pipe].base;
        if (hw.rd(b + kSrc0Addr) != t.base || hw.rd(b + kSrc2Addr) != t.base1 ||
            hw.rd(b + kYStride0) != t.stride || hw.rd(b + kYStride1) != t.stride1 ||
            hw.rd(b + kSrcFormat) != pipe.ubwcFormat() || hw.rd(b + kUnpack) != kTileUnpack ||
            hw.rd(b + kOpMode) != ubwcOpMode(pipe, t) ||
            hw.rd(b + kUbwcStatic) != kUbwcStaticRgb || hw.rd(b + kFetchConfig) != kFetchConfigUbwc) {
          l.ok = false;
          l.readback = true;
        }
      }
    }
    if (l.ok && ubwcStaged && !t.ubwc) {
      // Confirm the decoder is off before releasing a backing which it could still fetch.
      for (unsigned i = 0; i < path.count; ++i) {
        const uint64_t b = kMdp + kPipes[path.pipe[i].pipe].base;
        l.ok &= !(hw.rd(b + kOpMode) & kOpBwcEnable) && !(hw.rd(b + kSrcFormat) & kFormatFrameMask);
      }
      // The bank-bit word is not part of the linear fetch: it goes back to the surveyed value only once the decoder is off.
      if (l.ok)
        for (unsigned i = 0; i < path.count; ++i)
          hw.wr(kMdp + kPipes[path.pipe[i].pipe].base + kFetchConfig, path.pipe[i].fetchConfig);
      else l.readback = true;   // latched, and not what was written: the memory safety's, not a dropped frame's
    }
    if (l.ok && (scalerStaged || videoStaged) && !t.scale.scaled() && !t.video.scaled()) {
      for (unsigned side = 0; side < 2; ++side) {
        const auto expected = t.ubwc ? rgbScalerWords(side, inheritedScaler[side], true) : inheritedScaler[side];
        l.ok &= scaler::read(hw, side) == expected;
      }
      if (!l.ok) l.readback = true;
    }
    if (!l.ok || !sameProgram(current, t)) routeChanged();
    else baseMoved |= !sameTarget(current, t);
    if (l.ok) {
      if (scalerStaged && !t.scale.scaled())
        hw.note("RGB scaler restored inherited VIG geometry and registers");
      const bool leftVideo = videoStaged && !t.video.scaled();
      current = t;
      scalerStaged = t.scale.scaled();
      videoStaged = t.video.scaled();
      ubwcStaged = t.ubwc;
      if (bootPending) {   // the boot framebuffer's program is gone from the registers (taken, or written over): a caller sets shown after
        bootPending = false;
        slots.shown = slots.pending = -1;
      }
      // The route check follows the program the pipes now hold (docs/drivers/dpu.md, increment 2): the staged video's, or the BGRA one.
      clearYuvBase();
      if (t.video.scaled()) {
        overlay::Plan plan;
        scaler::YuvProgram program[2];
        if (videoPrograms(t, plan, program)) stageYuvBase(plan, program);
      }
      if (leftVideo) hw.note("video: the BGRA base program is back (SRC_FORMAT, CSC off, inherited QSEED words)");
      // Down after the flip that removed the video or the scaled desktop, or put a smaller one there.
      if (videoVotedKBps && fetchKBps(t) < videoVotedKBps) voteVideo(fetchKBps(t));
    }
    return l;
  }

  Latch present(const Target *frame, uint32_t flush, bool requireFrame, const overlay::CursorTarget *cursor,
                PianoDpuCursorResult *result, bool flushCursor = false)
  {
    using Result = PianoDpuCursorResult;
    const uint32_t cursorMask = cursor ? (cursorStaged ? overlay::kCursorStageFlush :
                                        overlay::cursorFlush(cursorShown, *cursor, flushCursor)) : 0;
    // Every answer passes done(): a request's flushMask and latchFrame (the flip trace) are read from it.
    const auto done = [&](Latch l) {
      l.mask = flush | cursorMask;
      if (l.ok && !l.acceptedFrame && !l.frame) l.frame = frames();
      if (!l.ok) routeChanged();   // staged words and shown state can differ from here on
      lastLatch = l;
      return l;
    };
    if (!flush && !cursorMask) return done({.ok = true});
    const bool retire = cursorMask && (cursorStaged || (cursorShown.visible() && cursorShown.slot != cursor->slot));
    const uint64_t ctl = path.flushPa() - kCtlFlush;
    const bool stages = cursorMask == overlay::kCursorStageFlush;   // the mixer stage is written: a show, a hide, a repair
    if (cursorMask) {
      // A failed readback can leave partially staged shadow registers.
      // Remember the write before touching either mixer.
      cursorStaged = true;
      if (cursor->visible() && !overlay::cursorPipe(hw, cursorShown, *cursor)) {
        cursorStaged = true;
        if (result) *result = Result::readback;
        return done({.ok = false, .readback = true});
      }
      if (stages) overlay::cursorStage(hw, ctl, cursor->visible());
      hw.barrier();
      if (stages && cursor->visible() && !overlay::cursorStageReads(hw, ctl, true)) {
        cursorStaged = true;
        if (result) *result = Result::readback;
        return done({.ok = false, .readback = true});
      }
    }
    // Submission stays nonblocking on the work loop. The worker owns this
    // transaction through CTL_FLUSH clearing, including a pure OUT_XY move.
    const uint32_t waitMask = flush | cursorMask;
    vsyncOn();
    if (frame) programFrame(*frame);
    hw.barrier();
    const bool sample = presentTiming.pending && frame && frame->surface && flush;
    const uint32_t frameBefore = sample ? frames() : 0;
    const uint64_t flushUs = sample ? hw.nowUs() : 0;
    const uint64_t beforeSeq = hw.lastVsyncSeq();
    hw.wr(path.flushPa(), flush | cursorMask);
    hw.barrier();
    still.afterFlush();
    // A replaced glyph is drained too before its IOVA can be recycled.
    Latch l = requireFrame || retire ? waitDirectLatch(scalerStaged ? scalerLatchLimitUs() : latchLimitUs(), beforeSeq)
                                    : waitLatch(waitMask, beforeSeq);
    l.flushed = true;
    if (sample) {
      presentTiming.flush(flushUs);
      if (l.ok && !l.acceptedFrame) {
        l.frame = frames();
        l.acceptedFrame = true;
      }
      presentTiming.latch(l, frameBefore);
    }
    vsyncOff();
    if (cursorMask) {
      if (l.ok && stages && !overlay::cursorStageReads(hw, ctl, cursor->visible())) {
        l.ok = false;
        l.readback = true;
        if (result) *result = Result::readback;
      }
      if (l.ok) {
        cursorShown = *cursor;
        cursorStaged = false;
      } else if (result && *result == Result::shown) {
        *result = Result::latch;
      }
    }
    if (l.ok) {
      // This latch took every program written before it: nothing a flush that did not latch could still reach is left in the
      // registers of the pipes it flushed.
      if ((flush & path.flushMask) == path.flushMask) rec.held = 0;
      if (cursorMask & overlay::kCursorFlush) rec.cursorHeld = -1;
    }
    return done(l);
  }

  // ------------------------------------------------------------------------------------------------------------ setup
  // The path from the survey, the DPU's interrupt enables off (this driver's from now on), their status cleared, then 20 ms:
  // whether the vsync status latches with its enable off (the latch wait and the underrun check rely on it), the underrun
  // baseline, the frame counter. True when the path can be flipped.
  bool setup(const Survey &s)
  {
    path = flipPath(s, cfg.flush);
    if (!path.ok) {
      hw.note("B1b: not flippable: %s", path.why);
      return false;
    }
    if (path.ctl == 0 && path.count == 2 && !cfg.flush) {
      yuvBase = {};
      cursorBase = overlay::makePlan({true, overlay::kCursorStage});
      // Preserve the firmware's opaque boot-plane blend words for both the
      // cursor and direct scanout on this route.
      for (unsigned side = 0; side < 2; ++side) {
        auto &stage = cursorBase.lm[side].fg[overlay::kCursorStage - 1];
        stage.op = s.lms[side].op[overlay::kCursorStage - 1];
        stage.constAlpha = s.lms[side].alpha[overlay::kCursorStage - 1];
      }
    }
    foundIntrEn = hw.rd(kMdp + kTopIntrEn);
    writeEn(0);
    hw.wr(kMdp + kTopIntrClear, 0xffffffffu);
    hw.barrier();
    mdssBefore = hw.rd(kMdss + kMdssIntrStatus);
    const uint32_t f0 = frames();
    hw.sleepMs(20);
    const uint32_t status = hw.rd(kMdp + kTopIntrStatus), f1 = frames();
    directCounterVerified = f1 != f0;
    rawLatch = (status & kVsyncIntf1) != 0;
    hw.wr(kMdp + kTopIntrClear, status);
    baseEn = rawLatch ? 0 : kUnderrunBits;
    if (baseEn) writeEn(baseEn);
    char list[64];
    size_t n = 0;
    list[0] = 0;
    for (unsigned i = 0; i < path.count && n < sizeof list; ++i)
      n += size_t(snprintf(list + n, sizeof list - n, "%s%s%s", i ? "+" : "", kPipes[path.pipe[i].pipe].name,
                           path.pipe[i].multirect ? " (2 rects)" : ""));
    hw.note("B1b: path %s, ctl%d flush %08x%s, alpha %s; dpu intr en was %08x (now %08x), status in 20 ms %08x (vsync %s with its "
            "enable off, underrun %s), mdss status %08x%s; intf1 frames %u -> %u%s",
            list, path.ctl, path.flushMask, cfg.flush ? " (piano-dpu-flush)" : "", path.alpha ? "on: cleared while a surface is shown" : "off",
            foundIntrEn, intrEn, status, rawLatch ? "latches" : "does NOT latch (underruns enabled to latch)",
            (status & kUnderrunBits) ? "SET" : "clear", mdssBefore, mdssBefore ? " (another block holds the line: no interrupt)" : "",
            f0, f1, path.counter ? "" : " (counter off)");
    if (cfg.underrun && (status & kUnderrunBits)) {
      hw.note("B1b: an underrun before any flip: the check would mean nothing (piano-dpu-underrun=0 ignores underruns); stopped");
      return false;
    }
    return true;
  }
  bool interruptWanted() const { return cfg.irq && !mdssBefore; }

  // Verify the boot framebuffer can latch before taking over its SMMU bank.
  bool reflushBootFramebuffer()
  {
    const uint32_t f0 = frames();
    const Latch l = flushTo(Target{});
    const uint32_t f1 = frames(), u = underruns();
    const bool pass = l.ok && (!path.counter || f1 != f0) && !(cfg.underrun && u);
    hw.note("flip 1: reflush 1/1: ctl%d flush %08x %s in %u us (%u vsync interrupts, %u waits), frames %u -> %u, underrun %s: %s",
            path.ctl, path.flushMask, l.ok ? "latched" : "did NOT latch", l.us, l.irqs, l.slices, f0, f1, u ? "SET" : "none",
            pass ? "pass" : "FAIL");
    if (!pass) fail(!l.ok ? "the reflush did not latch" : u ? "an underrun at the reflush" : "the frame counter stopped");
    return pass;
  }
  using ReserveExternal = bool (*)(const smmu::Tables &);
  bool smmuStart(const SmmuSurvey &m, bool identityVerified, ReserveExternal reserveExternal = nullptr)
  {
    SmmuIo io{hw};
    const uint32_t idr0 = io.rd(smmu::kIdr0), idr2 = io.rd(smmu::kIdr2);
    routes = smmu::mdssRoutes(m);
    plan = smmu::planBank(m, idr0, idr2, identityVerified);
    if (!plan.ok) {
      hw.note("smmu: not taken: %s (route %s)", plan.why, routeName(plan.route));
      return false;
    }
    tables.stage = plan.stage;
    if (!hw.allocTables(&tables.cpu, &tables.pa) || !hw.allocGuard(&guardPa)) {
      hw.note("smmu: no memory for the tables (%u pages, physically contiguous) or the guard page", smmu::kTablePages);
      return false;
    }
    smmu::buildTables(tables, [&](const void *p, size_t n) { hw.clean(p, n); });
    const Walk splash = smmu::lookup(tables, uint32_t(kSplash)), end = smmu::lookup(tables, uint32_t(kSplash + kSplashBytes - 4));
    const Walk window = smmu::lookup(tables, smmu::kWindowBase), low = smmu::lookup(tables, 0x1000);
    if (!splash.ok || splash.pa != kSplash || !end.ok || end.pa != kSplash + kSplashBytes - 4 || window.ok || low.ok) {
      hw.note("smmu: our own table does not translate as built: not taken");
      return false;
    }
    found = smmu::readBank(io, plan.cb);
    if ((found.sctlr & smmu::kSctlrM) != (route(m) == Route::bankOn ? smmu::kSctlrM : 0u)) {
      hw.note("smmu: bank %u's SCTLR changed since the survey (now %08x): not taken", plan.bank, found.sctlr);
      return false;
    }
    const bool externalReserved = reserveExternal && reserveExternal(tables);
    hw.note("smmu: bank %u (group %u, %s, cbar %08x cba2r %08x) as found: sctlr %08x tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x; idr0 %08x "
            "idr2 %08x (output %u bits); our table at %#llx (%u pages): identity 0x80000000-0xffffffff, windows %#x + %u x 32 MiB",
            plan.bank, plan.group, plan.stage == smmu::Stage::s1 ? "stage 1" : "stage 2", plan.cbar, plan.cba2r, found.sctlr, found.tcr,
            found.tcr2, found.ttbr0hi, found.ttbr0lo, found.mair0, idr0, idr2, smmu::kPaBits[plan.pasize], (unsigned long long)tables.pa,
            smmu::kTablePages, smmu::kWindowBase, smmu::kSlots);
    const smmu::EnableResult r = smmu::enableBank(plan, found, tables.pa, 50000, io);
    const smmu::BankRegs now = smmu::readBank(io, plan.cb);
    if (!r.ok) {
      hw.note("smmu: translation NOT on: %s; fsr %08x far %08x%08x fsynr0 %08x after %u us; bank %s (sctlr %08x ttbr0 %08x%08x)", r.why, r.fsr,
              r.farHi, r.farLo, r.fsynr0, r.watchedUs, r.restored ? "back as found" : "NOT as found", now.sctlr, now.ttbr0hi, now.ttbr0lo);
      return false;
    }
    smmuOn = true;
    sharedContext = externalReserved;
    hw.note("smmu: translation on in place: sctlr %08x tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x; fsr 0 for %u us of the display's "
            "own fetches", now.sctlr, now.tcr, now.tcr2, now.ttbr0hi, now.ttbr0lo, now.mair0, r.watchedUs);
    return true;
  }
  bool smmuStop(const char *why)
  {
    if (!smmuOn) return true;
    if (sharedContext) return false; // a shared root stays pinned for the boot
    SmmuIo io{hw};
    const bool ok = smmu::restoreBank(plan, found, io);
    const smmu::BankRegs now = smmu::readBank(io, plan.cb);
    hw.note("smmu: translation back as found (%s): %s (sctlr %08x ttbr0 %08x%08x tcr %08x)", why, ok ? "done" : "readback DIFFERS",
            now.sctlr, now.ttbr0hi, now.ttbr0lo, now.tcr);
    if (ok) smmuOn = false;
    return ok;
  }

  // The caller transfers the pin before installing PTEs. On failure the pin
  // is releasable only after an acknowledged cleanup.
  bool mapPages(unsigned s, unsigned count, const char **why)
  {
    if (!smmu::mapSlot(tables, s, pages, count, guardPa, [&](const void *p, size_t n) { hw.clean(p, n); }, why)) return false;
    SmmuIo io{hw};
    const uint32_t iova = smmu::mappingIova(s, count);
    const Walk first = smmu::lookup(tables, iova), last = smmu::lookup(tables, iova + (count - 1) * 4096u + 4092u);
    const Walk guard = smmu::lookup(tables, iova + count * 4096u);
    const bool synced = syncPrimarySlot(io, s, count);
    if (!first.ok || first.pa != pages[0] || !last.ok || last.pa != pages[count - 1] + 4092 || !guard.ok || guard.pa != guardPa || !synced) {
      *why = synced ? "the window does not translate as written" : "TLB sync timeout";
      window(s).quarantined = !unmap(s);
      return false;
    }
    return true;
  }
  bool unmap(unsigned s)
  {
    SmmuIo io{hw};
    smmu::unmapSlot(tables, s, [&](const void *p, size_t n) { hw.clean(p, n); });
    return syncPrimarySlot(io, s, window(s).pages);
  }

  bool startServing(const Survey &s, const SmmuSurvey &m, bool identityVerified, ReserveExternal reserveExternal = nullptr)
  {
    if (quarantined()) return false;
    st.windowStartUs = hw.nowUs();
    if (!pages) {
      hw.note("B1b: no page list (%u entries)", smmu::kWidePages);
      return false;
    }
    if (!setup(s)) return false;
    if (interruptWanted()) hw.attachIrq();   // the DPU's enables are off and the MDSS line is low: attaching raises nothing
    if (!reflushBootFramebuffer()) return false;
    if (!smmuStart(m, identityVerified, reserveExternal)) {
      fail("the SMMU bank was not taken");
      return false;
    }
    state = State::ready;
    hw.note("B1b: serving flips: %u windows, latch timeout %u ms, watch %u s, "
            "vsync %s; a window's surface is prepared with its own direction (read-only only when refused)", smmu::kSlots,
            cfg.latchMs, cfg.watchS, hw.irqLive() ? "interrupt" : "polled");
    hw.note("B1b: a latch that does not come, or an underrun, drops that frame: %u in a row within %u ms give flips up (the boot "
            "framebuffer back, copies), a flip %u ms later takes them back, %u times a boot",
            cfg.missStreak, missWindowMs(), cfg.rearmMs, cfg.rearms);
    return true;
  }

  // ------------------------------------------------------------------------------------------------------- the service
  smmu::Slot &window(unsigned s) { return s < smmu::kSlots ? slots.slot[s] : cursorSlots[s - smmu::kSlots]; }

  bool evict(unsigned s)
  {
    if (!unmap(s)) {
      slots.slot[s].quarantined = true;
      hw.note("flip: TLB invalidation timed out for window %u; keeping its pin", s);
      return false;
    }
    releaseSlot(s);
    return true;
  }
  // The windows whose invalidation was not acknowledged when they went, tried again when a window is wanted. One that still is not stays
  // out of use with its pin (victim, find) and is no one else's: the window taken instead has a TLB sync of its own (mapPages).
  void reclaimWindows()
  {
    for (unsigned i = 0; i < smmu::kSlots; ++i)
      if (slots.slot[i].quarantined && int(i) != slots.shown && int(i) != slots.pending && !(rec.held & (1u << i))) evict(i);
  }
  bool evictCursor(unsigned s)
  {
    auto &w = window(s);
    if (!w.key) return true;
    if (!unmap(s)) {
      w.quarantined = true;
      return false;
    }
    hw.surfaceRelease(w.cookie);
    w = {};
    return true;
  }
  void releaseSlot(unsigned s)
  {
    hw.surfaceRelease(slots.slot[s].cookie);
    slots.clear(s);
    submitted[s] = {};
    cleanEpochs[s] = {};
    backingBytes[s] = 0;
    directStamp[s] = {};
    ++st.evictions;
  }
  uint32_t refuse(PianoDpuFlipRequest &r, uint32_t why)
  {
    ++st.refused[why < kPianoDpuFlipResults ? why : 0];
    ++st.windowRefused;
    r.result = why;
    summary(false);
    return why;
  }
  // The flush the transition to t needs: none while the base keeps its kind (BGRA to BGRA, video to video: the pipes' own address words),
  // the whole base plan's when the video starts or ends (the program words, the scaler and the CSC change with it).
  uint32_t transitionFlush(const Target &t) const
  {
    return t.video == current.video && t.scale == current.scale ? 0 : overlay::makePlan({true, 0}).flush;
  }
  bool linearProgram(const Target &t)
  {
    if (path.count != 2 || cfg.flush || !directCounterVerified || !bondedDirect() ||
        (hw.rd(path.flushPa()) & path.flushMask)) return false;
    for (unsigned side = 0; side < 2; ++side) {
      const auto &p = path.pipe[side];
      const uint64_t b = kMdp + kPipes[p.pipe].base;
      if (p.multirect || hw.rd(b + kSrc0Addr) != rectAddress(p.offset[0], t) ||
          (hw.rd(b + kYStride0) & 0xffffu) != t.stride || hw.rd(b + kUnpack) != p.unpack ||
          hw.rd(b + kSrcFormat) != (p.format[0] & ~(t.surface && path.alpha ? kFormatAlphaEnable : 0)) ||
          (hw.rd(b + kOpMode) & kOpBwcEnable)) return false;
    }
    return true;
  }

  // The new frame of window s latched and faulted there, or its tiles did not decode: its picture is not whole. The one before it
  // (back) goes on the panel again; the window is let go once both links passed that flush. No drain: every pin stays (quarantined),
  // a pipe may still fetch it.
  uint32_t withdraw(PianoDpuFlipRequest &r, unsigned s, Target back, const char *what)
  {
    ++st.withdrawn;
    r.latchTimeAbs = r.latchSeq = 0;   // that latch presented nothing
    // The same memory shown from another offset: no whole picture there either. The boot framebuffer until the caller copied this frame.
    if (int(s) == slots.shown ||
        (fetchKBps(back) > videoVotedKBps && !voteVideo(fetchKBps(back)))) back = Target{};
    const bool program = scalerStaged || videoStaged || back.scale.scaled() || back.video.scaled();
    const Latch l = flushTo(back, program ? overlay::makePlan({true, 0}).flush : path.flushMask);
    if (!l.ok || !unambiguousBank() || (path.count == 2 && !cfg.flush && !program && !back.ubwc && !linearProgram(back))) {
      fail("a faulted frame could not be taken off the panel");
      quarantine();
      return refuse(r, kPianoDpuFlipFault);
    }
    const Fault f = fault();   // read again: the external output's may have joined it since
    if (f.owner == FaultOwner::unclear) {
      noteFault(f, "while a faulted frame was taken off");
      revert("SMMU faults of both outputs");
      return refuse(r, kPianoDpuFlipFault);
    }
    if (f.owner != FaultOwner::none) chargeFault(f, "at a flip: the frame is taken off, the one before it is back");
    evict(s);
    slots.pending = -1;
    if (!back.surface) {
      slots.shown = -1;
      ++st.toBoot;
    }
    underruns();   // the withdrawn frame's are not the next one's
    troubled(what, "the frame before it is back", false);
    return refuse(r, kPianoDpuFlipFault);
  }

  bool conflictsWithLiveLayout(const void *memory, const Target &next) const
  {
    for (unsigned i = 0; i < smmu::kSlots; ++i) {
      if (int(i) != slots.shown && int(i) != slots.pending && !(rec.held & (1u << i))) continue;
      if (slots.slot[i].key2 != memory) continue;
      // Two full frames cannot be disjoint in one window.
      if (readsDifferently(submitted[i], next)) return true;
    }
    return false;
  }

  // The address of the mapping in a slot, by its pages (DpuSmmu.h mappingIova).
  uint32_t slotBase(unsigned slot) const { return smmu::mappingIova(slot, slots.slot[slot].pages); }

  // scale: a desktop of another size than the panel (empty: the panel's own).
  Target frameTarget(unsigned slot, const PianoDpuFlipRequest &r, const UbwcFrame *ubwc, overlay::BaseSize scale = {}) const
  {
    Target t{slotBase(slot) + uint32_t(r.offset), uint32_t(r.rowBytes), true, scale};
    if (!ubwc) return t;
    t.ubwc = true;
    t.base1 = slotBase(slot) + uint32_t(ubwc->metaOffset);
    t.stride1 = uint32_t(ubwc->metaStride);
    t.compressed = {uint32_t(r.width), uint32_t(r.height), ubwc->seed, uint32_t(r.offset), t.stride,
                    uint32_t(ubwc->dataBytes), uint32_t(ubwc->metaOffset), t.stride1, uint32_t(ubwc->metaBytes)};
    return t;
  }

  uint32_t flipSurface(PianoDpuFlipRequest &r, bool producerComplete = false, const overlay::CursorTarget *cursor = nullptr,
                       PianoDpuCursorResult *cursorResult = nullptr, const VideoFrame *video = nullptr,
                       const UbwcFrame *ubwc = nullptr)
  {
    const uint64_t t0 = hw.nowUs();
    r.latchTimeAbs = r.latchSeq = 0;
    r.latchUs = r.workUs = 0;
    if (state != State::ready) return refuse(r, kPianoDpuFlipOff);
    // A suspended engine (giveUp) serves nothing until its quiet time passed; the request that comes then is the re-arm flip.
    const bool rearm = rec.suspended();
    if (rearm && !rearmDue(hw.nowUs())) return refuse(r, kPianoDpuFlipOff);
    const Need need = video ? checkVideo(r, *video) : checkSurface(r, ubwc ? kUbwcVersion : kPianoDpuFlipVersion, ubwc);
    if (need.result != kPianoDpuFlipShown) return refuse(r, need.result);
    const uint64_t end = need.offset + need.bytes;
    if (ubwc) {
      for (unsigned i = 0; i < path.count; ++i) {
        const PipeState &ps = path.pipe[i];
        const auto origin = splashOrigin(ps.addr[0], kSplashStride, ps.srcXy, 4);
        const auto src = size(ps.srcSize);
        if (ps.multirect || ps.offset[0] % 4 || !src.w || !src.h ||
            origin.x + src.w > r.width || origin.y + src.h > r.height)
          return refuse(r, kPianoDpuFlipPlan);
      }
      const uint64_t length = hw.surfaceLength(r);
      if (end > length || length > uint64_t(smmu::kSlotPages - smmu::kGuardPages) * 4096)
        return refuse(r, kPianoDpuFlipSize);
    }
    for (unsigned i = 0; i < smmu::kSlots; ++i)
      if (slots.slot[i].key == r.surface && slots.slot[i].key2 != r.memory) cleanEpochs[i] = {};
    const auto currentBacking = [&] {
      return hw.surfaceBackingCurrent(r) && (!ubwc || hw.surfaceDirectCurrent(r, ubwc->seed));
    };
    if (!currentBacking()) return refuse(r, kPianoDpuFlipStale);
    int s = slots.find(r.surface, r.memory);
    uint64_t mapUs = 0;
    bool mapped = false;
    if (s < 0) {
      reclaimWindows();
      s = slots.victim(rec.held);   // never a window an unanswered flush can still reach
      if (s < 0) {
        // On the panel, waiting, or held by a flush that did not latch: this frame cannot be shown either.
        if (!rec.held) return refuse(r, kPianoDpuFlipSlots);
        troubled("every window is held by flushes that did not latch", "no window for this frame", false);
        return refuse(r, state == State::ready ? kPianoDpuFlipSlots : kPianoDpuFlipOff);
      }
      if (slots.slot[s].key && !evict(unsigned(s))) return refuse(r, kPianoDpuFlipMemory);
      const uint64_t length = hw.surfaceLength(r);
      if (end > length || length > uint64_t(smmu::kSlotPages - smmu::kGuardPages) * 4096)
        return refuse(r, kPianoDpuFlipSize);
      unsigned count = 0;
      void *cookie = nullptr;
      const char *why = "?";
      if (!hw.surfaceMap(r, pages, smmu::kSlotPages - smmu::kGuardPages, &count, &cookie, &why)) {
        hw.note("flip: a %llux%llu surface not mapped: %s", (unsigned long long)r.width, (unsigned long long)r.height, why);
        return refuse(r, kPianoDpuFlipMemory);
      }
      if (uint64_t(count) * 4096 < end) {
        hw.surfaceRelease(cookie);
        return refuse(r, kPianoDpuFlipSize);
      }
      directStamp[unsigned(s)] = {};
      slots.take(unsigned(s), r.surface, r.memory, cookie, count);
      if (!mapPages(unsigned(s), count, &why)) {
        hw.note("flip: a %llux%llu surface not mapped into window %d: %s", (unsigned long long)r.width, (unsigned long long)r.height, s, why);
        if (!slots.slot[s].quarantined) releaseSlot(unsigned(s));
        return refuse(r, kPianoDpuFlipMemory);
      }
      backingBytes[s] = length;
      cleanEpochs[s] = {};
      mapUs = hw.nowUs() - t0;
      mapped = true;
      ++st.maps;
      st.mapUs += mapUs;
    }
    const uint64_t c0 = hw.nowUs();
    // A reused descriptor can be offered with a different plane offset or pitch.
    // The mapped span bounds every fetch.
    const uint64_t length = hw.surfaceLength(r);
    if (end > length || length != backingBytes[s] || (ubwc && end > uint64_t(slots.slot[s].pages) * 4096)) {
      cleanEpochs[s] = {};
      ++st.cleanReasons[unsigned(CleanReason::backing)];
      return refuse(r, kPianoDpuFlipSize);
    }
    Target t = frameTarget(unsigned(s), r, ubwc);
    if (video) {
      t.video = {uint32_t(r.width), uint32_t(r.height)};
      t.base1 = slotBase(unsigned(s)) + uint32_t(video->offset1);
      t.stride1 = uint32_t(video->rowBytes1);
      t.matrix = video->matrix;
    }
    if (conflictsWithLiveLayout(r.memory, t)) return refuse(r, kPianoDpuFlipFormat);
    const auto action = cleanForFlip(unsigned(s), r, need, producerComplete, mapped);
    if (action == CleanEpoch::Action::refused) return refuse(r, kPianoDpuFlipClean);
    if (!currentBacking()) {
      cleanEpochs[s] = {};
      return refuse(r, kPianoDpuFlipStale);
    }
    const uint64_t cleanUs = hw.nowUs() - c0;
    if (s == slots.shown && !bootPending && current.video.scaled() == t.video.scaled() && current.ubwc == t.ubwc &&
        sameFetch(current, t)) {
      Latch c{};
      if (cursor) c = present(nullptr, 0, false, cursor, cursorResult);
      r.flushMask = c.mask;   // a reshow flushes the cursor's bits alone (none without a cursor update)
      c.publish(r);
      if (cursor && !c.ok) {
        // A word that did not read back leaves the stage unknown: the memory safety's revert. A latch that did not come drops
        // this cursor update alone (the frame under it is unchanged and stays shown).
        if (c.readback) {
          revert("a DMA4 cursor update did not read back");
          return refuse(r, kPianoDpuFlipLatch);
        }
        if (cursor->visible()) rec.cursorHeld = cursor->slot;
        return refuse(r, dropped("a DMA4 cursor update did not latch", c, false));
      }
      if (t.ubwc) shownFaults += ubwcError();
      if (!settleFault("under the frame shown")) {
        revert("unsettled memory fault at reshow");
        return refuse(r, kPianoDpuFlipFault);
      }
      current = submitted[s] = t;   // the same fetch: the revision a capture has to find is this one's
      ++st.reshows;
      st.recordCleanShown(action);
      if (cfg.cadenceS) ++cad.reshows;
      ++st.windowFlips;
      r.result = kPianoDpuFlipShown;
      r.workUs = uint32_t(hw.nowUs() - t0);
      st.workUs += r.workUs;
      st.copyUs += r.copyUs ? r.copyUs : 39000;
      // No flush of the base pipes went out: a reshow ends no streak of drops or underruns and is no re-arm flip (latchClean).
      summary(false);
      return r.result;
    }
    if (!settleFault("under the frame before a flip")) {   // not the new frame's: it has not been fetched yet
      revert("an SMMU fault before a flip");
      return refuse(r, kPianoDpuFlipFault);
    }
    if (t.ubwc && !pianodpu::ubwc::programDecoder(hw, decoderTold)) return refuse(r, kPianoDpuFlipFormat);
    const Target before = current;
    submitted[s] = t;
    slots.pending = s;
    uint32_t ringFrame = 0, ringLine = 0;
    if (ring.on()) {
      ringFrame = frames();
      ringLine = intf(1, kIntfLineCount);
    }
    const uint64_t p0 = hw.nowUs();
    const Latch l = flushTo(t, transitionFlush(t), cursor, cursorResult);
    r.latchUs = l.us;
    r.flushMask = l.mask;
    l.publish(r);
    if (!l.ok) {
      if (!settleFault("at a flip that did not latch")) {
        revert("SMMU fault without a confirmed latch");
        return refuse(r, kPianoDpuFlipFault);
      }
      // Latched and not what was written (the decoder did not confirm off, a word did not read back): the memory safety's.
      if (l.readback) {
        revert("the flip's program did not read back");
        return refuse(r, kPianoDpuFlipLatch);
      }
      // The frame is dropped, the one before it stays. This window, and the glyph the flush staged, may still be taken by a frame
      // start to come: held (never a victim) until a latch of those pipes has passed.
      rec.held |= 1u << unsigned(s);
      if (cursor && cursor->visible()) rec.cursorHeld = cursor->slot;
      return refuse(r, dropped("a flip did not latch", l, true));
    }
    if (video && !videoReadback()) {
      revert("the video program readback differed");
      return refuse(r, kPianoDpuFlipPlan);
    }
    const Fault f = fault();
    const uint32_t u = underruns();
    if (f.owner == FaultOwner::panel && smmu::windowAt(f.address) == s) return withdraw(r, unsigned(s), before, "an SMMU fault in a new frame");
    if (f.owner == FaultOwner::unclear) {
      noteFault(f, "at a flip");
      revert("an SMMU fault at a flip");
      return refuse(r, kPianoDpuFlipFault);
    }
    if (f.owner != FaultOwner::none) {   // the outgoing frame's, a cursor image's or the external output's: this frame stays
      chargeFault(f, "at a flip");
      if (cursor && cursorResult && f.owner == FaultOwner::panel && smmu::windowAt(f.address) == cursor->slot)
        *cursorResult = PianoDpuCursorResult::fault;
    }
    if (t.ubwc && ubwcError()) return withdraw(r, unsigned(s), before, "a UBWC decode error in a new frame");
    const bool underrun = cfg.underrun && u;
    if (underrun) hw.note("flip: underrun %08x at a flip", u);
    slots.shown = s;
    slots.pending = -1;
    const uint64_t work = p0 - t0;   // map + clean: the CPU's part (the latch is a wait)
    if (cfg.cadenceS) cadenceFlip(hw.nowUs(), t0, cleanUs, l.us, work);
    if (ring.on()) ringFlip(ringFrame, ringLine, l, work);
    r.result = kPianoDpuFlipShown;
    r.workUs = uint32_t(work);
    ++st.flips;
    st.recordCleanShown(action);
    ++st.windowFlips;
    st.latchUs += l.us;
    if (l.us > st.latchMaxUs) st.latchMaxUs = l.us;
    st.workUs += work;
    st.copyUs += r.copyUs ? r.copyUs : 39000;
    if (st.flips <= cfg.detailFlips)
      hw.note("flip %llu: %llux%llu row %llu -> window %d iova %#x%s, clean %llu us, ctl%d flush %08x latched in %u us (%u vsync "
              "interrupts)", (unsigned long long)st.flips, (unsigned long long)r.width, (unsigned long long)r.height,
              (unsigned long long)r.rowBytes, s, t.base, mapped ? " (mapped now)" : "", (unsigned long long)cleanUs, path.ctl,
              path.flushMask, l.us, l.irqs);
    if (underrun) {
      // The frame latched and is on the panel; the underrun is this frame's (a line or so fetched late): counted, the frame
      // stays, the next flip is served as any other. A streak of them gives flips up like a streak of drops (the boot framebuffer
      // is back then: the frame is refused).
      ++st.underrunFrames;
      if (rearm) rearmed(l);   // the flip latched: the engine takes frames again
      if (troubled("an underrun at a flip", "the frame stays on the panel", true)) return r.result;
      return refuse(r, kPianoDpuFlipUnderrun);
    }
    if (rearm) rearmed(l);
    else latchClean();
    summary(false);
    return r.result;
  }
  // Back to the boot framebuffer (the caller copied a frame there).
  uint32_t toBoot(PianoDpuFlipRequest &r, bool keepCursor = false)
  {
    r.result = kPianoDpuFlipShown;
    r.latchTimeAbs = r.latchSeq = 0;
    r.latchUs = r.workUs = 0;
    if (directBusy()) return r.result = kPianoDpuFlipPaused;
    if ((!keepCursor || cursorStaged) && !clearCursor()) return r.result = kPianoDpuFlipIndeterminate;
    if (state != State::ready || (slots.shown < 0 && !scalerStaged && !videoStaged)) return r.result;
    const uint32_t mask = scalerStaged || videoStaged ? overlay::makePlan({true, 0}).flush : 0;
    const bool base = mask != 0 || slots.shown >= 0;   // a flush of the base pipes (else the cursor's bits alone)
    Latch l = flushTo(Target{}, mask);
    r.latchUs = l.us;
    bool late = false;
    if (!l.ok && !l.readback) {
      // The caller holds the boot framebuffer as shown once this returns, whatever the answer (it copied a frame there): the same
      // flush once more, the registers already holding its words. Latched: the request stands and the lateness is counted.
      l = flushTo(Target{}, mask);
      r.latchUs += l.us;
      late = l.ok;
    }
    r.flushMask = l.mask;
    l.publish(r);
    if (late) {
      // Flips off for the boot or suspended with the boot framebuffer on the panel: the request stands either way.
      if (!troubled("the flip back to the boot framebuffer was late", "it latched at its second flush", true))
        return r.result = quarantined() ? kPianoDpuFlipIndeterminate : r.result;
    } else if (!l.ok) {
      if (l.readback) {
        revert("the flip back to the boot framebuffer did not read back");
        if (quarantined()) return r.result = kPianoDpuFlipIndeterminate;   // the boot framebuffer is not known to be on the panel
      } else if (toBootDropped(l)) {
        r.result = scalerStaged || videoStaged || quarantined() ? kPianoDpuFlipIndeterminate : kPianoDpuFlipLatch;
        return r.result;
      }
    } else if (base) latchClean();
    // The boot framebuffer is on the panel: latched here, or by the give-up's own flush.
    slots.shown = slots.pending = -1;
    ++st.toBoot;
    return r.result;
  }
  uint32_t request(PianoDpuFlipRequest &r, bool producerComplete = false, bool keepCursor = false)
  {
    if (r.size < sizeof(PianoDpuFlipRequest) || r.version != kPianoDpuFlipVersion) return r.result = kPianoDpuFlipVersionMismatch;
    if (quarantined()) {
      r.latchTimeAbs = r.latchSeq = 0;
      r.latchUs = r.workUs = 0;
      return r.result = kPianoDpuFlipIndeterminate;
    }
    if (needsNativeCopy()) return r.result = kPianoDpuFlipPaused;
    if (directBusy()) return r.result = kPianoDpuFlipPaused;
    return r.surface ? flipSurface(r, producerComplete) : toBoot(r, keepCursor);
  }

  uint32_t requestUbwc(UbwcRequest &u, PianoDpuCursorRequest *cursor = nullptr)
  {
    auto &r = u.flip;
    r.latchTimeAbs = r.latchSeq = 0;
    r.latchUs = r.workUs = 0;
    if (r.size < sizeof(u) || r.version != kUbwcVersion) return r.result = kPianoDpuFlipVersionMismatch;
    if (r.surface && !r.memory) return r.result = kPianoDpuFlipMemory;
    if (r.surface && !u.producerComplete) return r.result = kPianoDpuFlipFence;
    if (quarantined()) return r.result = kPianoDpuFlipIndeterminate;
    if (needsNativeCopy() || directBusy()) return r.result = kPianoDpuFlipPaused;
    if (cursor) {
      if (!r.surface || !cursor->flipFrame || cursor->op != PianoDpuCursorOp::update)
        return r.result = kPianoDpuFlipCursorRefused;
      r.result = kPianoDpuFlipCursorRefused;
      if (requestCursor(*cursor, false, &u) != PianoDpuCursorResult::shown && r.result == kPianoDpuFlipShown)
        r.result = kPianoDpuFlipCursorRefused;
      return r.result;
    }
    return r.surface ? flipSurface(r, u.producerComplete, nullptr, nullptr, nullptr, &u.plane) : toBoot(r);
  }

  bool directBusy() const { return directShown || directUncertain; }
  bool cursorVisible() const { return cursorShown.visible(); }

  bool clearCursor()
  {
    if (!cursorShown.visible() && !cursorStaged) return true;
    if (quarantined() || directUncertain) return false;
    const overlay::CursorTarget hidden;
    Latch l = present(nullptr, 0, false, &hidden, nullptr);
    if (l.ok) return true;   // the cursor's own latch: no word for the streaks (latchClean)
    if (directShown) {
      directUncertain = directFailed = true;
      return false;
    }
    if (l.readback) {
      revert("DMA4 cursor removal did not read back");
      return !quarantined();
    }
    // A latch that did not come. The callers need the plane really off (a slice's transaction, a direct lease): the same flush
    // once more. Latched: off it is, the lateness counted.
    l = present(nullptr, 0, false, &hidden, nullptr);
    if (l.ok) {
      troubled("DMA4 cursor removal was late", "the plane went off at its second flush", true);
      return true;
    }
    // Still pending: a request like any other (the stage registers go back to the cursor software shows), counted; the removal
    // is refused and flips stay on.
    dropped("DMA4 cursor removal failed", l, false);
    return false;
  }

  bool cursorDisplay(bool on)
  {
    cursorDisplayOn = on;
    return on || clearCursor();
  }

  using CursorResult = PianoDpuCursorResult;

  // The fullscreen-video base (docs/drivers/dpu.md, "YUV base plane, increment 1"): the plan the flip staged (overlay::makeVideoPlan, the
  // desktop's VIG0+VIG1 at the cursor-compatible stage) and the YUV program written to each base pipe. The route check then compares the
  // base pipes against these words, the format/unpack/op-mode/CSC/scaler the video needs, not the surveyed BGRA ones, so the DMA4 cursor
  // keeps working over a video; every other check (crossbar, stages, CTL, SMMU, bond) is unchanged and a foreign pipe in any stage still
  // refuses. False (nothing changed) when no route plan was surveyed, or the plan is not a video plan at the surveyed base stage.
  bool stageYuvBase(const overlay::Plan &plan, const scaler::YuvProgram (&program)[2])
  {
    if (!cursorBase.ok || yuvBase.on || !plan.ok || !plan.yuv || plan.baseStage != overlay::kCursorStage) return false;
    cursorBaseBgra = cursorBase;
    cursorBase = plan;
    for (unsigned side = 0; side < 2; ++side) {
      // Keep the firmware's opaque blend words, as setup() does for the BGRA base.
      auto &stage = cursorBase.lm[side].fg[overlay::kCursorStage - 1];
      stage.op = cursorBaseBgra.lm[side].fg[overlay::kCursorStage - 1].op;
      stage.constAlpha = cursorBaseBgra.lm[side].fg[overlay::kCursorStage - 1].constAlpha;
      yuvBase.pipe[side] = program[side];
    }
    yuvBase.on = true;
    yuvBase.plan = plan;
    return true;
  }
  bool videoOn() const { return yuvBase.on; }
  const scaler::YuvProgram &videoProgram(unsigned side) const { return yuvBase.pipe[side]; }
  void clearYuvBase()
  {
    if (!yuvBase.on) return;
    cursorBase = cursorBaseBgra;
    yuvBase = {};
  }

  // The words of a base pipe that a flip of the same program writes: what current says of its planes. A compressed base has its metadata
  // in the second pair; the video's second plane is videoReadback's.
  bool basePlanes(unsigned side, overlay::RouteRefusal *why)
  {
    using C = PianoDpuRouteCheck;
    const uint64_t b = kMdp + kPipes[side].base;
    const auto holds = [&](C check, uint32_t read, uint32_t expected) {
      if (read != expected && why) *why = {check, side, 0, read, expected};
      return read == expected;
    };
    return holds(C::pipeAddr, hw.rd(b + kSrc0Addr), current.base) &&
           holds(C::pipeStride, hw.rd(b + kYStride0) & 0xffffu, current.stride) &&
           (!current.ubwc || (holds(C::pipeAddr, hw.rd(b + kSrc2Addr), current.base1) &&
                              holds(C::pipeStride, hw.rd(b + kYStride1), current.stride1)));
  }

  // The route the cursor plane needs (docs/drivers/dpu.md section 4.2.6): the boot path's crossbar exactly as the plan has it, so
  // that a quarantining flush puts back what was there. Two checks compare what DMA4 needs rather than the boot's words: a VIG
  // QSEED3 scaler left on at 1:1 (source and output one size, unity phase steps) passes the VIG pixels unchanged and DMA4 is
  // blended after it, and a mixer stage the plan leaves unused may select nothing in other words than 0xc0c0
  // (overlay::matchesSingleBase). why (optional) receives the first failing check with the read word and the word it wanted:
  // the pads refused every cursor request and the check was never named (private ROOT-CAUSE-cursor.md). Over a scaled desktop the
  // halves and the QSEED3 words are the ones programFrame wrote for its size.
  bool cursorRoute(overlay::RouteRefusal *why = nullptr)
  {
    using C = PianoDpuRouteCheck;
    const auto fail = [&](C check, unsigned side, uint32_t read, uint32_t expected) {
      if (why) *why = {check, side, 0, read, expected};
      return false;
    };
    if (!cursorBase.ok) return fail(C::base, path.ctl < 0 ? 0 : unsigned(path.ctl), path.count, 2);
    if (!directCounterVerified) return fail(C::counter, 0, 0, 1);
    if (!bondedDirect(why)) return false;
    SmmuIo io{hw};
    const auto installed = smmu::wantRegs(plan, found, tables.pa);
    const uint32_t sctlr = io.rd(plan.cb + smmu::kSctlr);
    if (!(sctlr & smmu::kSctlrM)) return fail(C::smmuSctlr, 0, sctlr, installed.sctlr);
    const uint32_t ttbr0lo = io.rd(plan.cb + smmu::kTtbr0Lo), ttbr0hi = io.rd(plan.cb + smmu::kTtbr0Hi);
    if (ttbr0lo != installed.ttbr0lo) return fail(C::smmuTtbr0, 0, ttbr0lo, installed.ttbr0lo);
    if (ttbr0hi != installed.ttbr0hi) return fail(C::smmuTtbr0, 0, ttbr0hi, installed.ttbr0hi);
    const uint32_t tcr = io.rd(plan.cb + smmu::kTcr);
    if (tcr != installed.tcr) return fail(C::smmuTcr, 0, tcr, installed.tcr);
    if (plan.stage == smmu::Stage::s1) {
      const uint32_t tcr2 = io.rd(plan.cb + smmu::kTcr2);
      if (tcr2 != installed.tcr2) return fail(C::smmuTcr2, 0, tcr2, installed.tcr2);
      const uint32_t mair0 = io.rd(plan.cb + smmu::kMair0) & 0xffu;
      if (mair0 != installed.mair0) return fail(C::smmuMair0, 0, mair0, installed.mair0);
    }
    const uint32_t s2cr = io.rd(smmu::s2crOffset(plan.group)) & 0x300ffu;
    if (s2cr != plan.bank) return fail(C::smmuS2cr, 0, s2cr, plan.bank);
    const uint32_t smr = io.rd(smmu::smrOffset(plan.group));
    if (!smrCovers(smr, kStreamDpu)) return fail(C::smmuSmr, 0, smr, kStreamDpu);
    auto base = sizedBase(current.scale);
    if (cursorShown.visible()) overlay::addCursorStage(base);
    for (unsigned side = 0; side < 2; ++side) {
      const auto &p = path.pipe[side];
      const uint64_t b = kMdp + kPipes[side].base;
      if (p.pipe != side) return fail(C::pipeIndex, side, unsigned(p.pipe), side);
      if (p.offset[0]) return fail(C::pipeOffset, side, p.offset[0], 0);
      if (p.multirect) return fail(C::pipeMultirect, side, 1, 0);
      const auto &yuv = yuvBase.pipe[side];
      if (yuvBase.on) {
        // The video's scaler program, word for word: mode, luma and chroma phase steps.
        constexpr uint32_t video[] = {scaler::kMode, scaler::kStepX, scaler::kStepY, scaler::kBlock + 0x18, scaler::kBlock + 0x1c};
        for (const uint32_t reg : video) {
          const uint32_t got = hw.rd(b + reg), want = scaler::value(yuv.scaler, reg);
          if (got != want) return fail(C::pipeQseed, side, got, want);
        }
      } else if (current.scale.scaled()) {
        const auto want = scaler::rgb(side, current.scale, p.opMode);
        constexpr uint32_t desktop[] = {scaler::kMode, scaler::kStepX, scaler::kStepY, scaler::kPreload};
        for (const uint32_t reg : desktop) {
          const uint32_t mask = scaler::rgbRegisterMask(reg), got = hw.rd(b + reg) & mask;
          if (got != (scaler::value(want, reg) & mask)) return fail(C::pipeQseed, side, got, scaler::value(want, reg) & mask);
        }
      } else if (hw.rd(b + scaler::kMode) & scaler::kEnabled) {
        // The firmware's scaler at 1:1: the size it takes is the size it gives, in unit steps.
        const uint32_t src = hw.rd(b + kSrcSize), out = hw.rd(b + kOutSize);
        if (src != out) return fail(C::pipeQseed, side, src, out);
        const uint32_t stepX = hw.rd(b + scaler::kStepX), stepY = hw.rd(b + scaler::kStepY);
        if (stepX != scaler::kUnityStep) return fail(C::pipeQseed, side, stepX, scaler::kUnityStep);
        if (stepY != scaler::kUnityStep) return fail(C::pipeQseed, side, stepY, scaler::kUnityStep);
      }
      if (!basePlanes(side, why)) return false;
      const uint32_t wantUnpack = yuvBase.on ? yuv.unpack : current.ubwc ? kTileUnpack : p.unpack;
      const uint32_t unpack = hw.rd(b + kUnpack);
      if (unpack != wantUnpack) return fail(C::pipeUnpack, side, unpack, wantUnpack);
      // A compressed base holds the decoder program (programFrame): BWC_EN and the UBWC frame format.
      const uint32_t wantOp = yuvBase.on ? scaler::value(yuv.scaler, kOpMode) : p.opMode | (current.ubwc ? kOpBwcEnable : 0u) |
                                                (current.scale.scaled() ? scaler::kPixelExtensionOverride : 0u);
      const uint32_t opMode = hw.rd(b + kOpMode);
      if (opMode != wantOp) return fail(C::pipeOpMode, side, opMode, wantOp);
      if (yuvBase.on) {   // the colour conversion is on, with the matrix the video staged
        const uint32_t csc = hw.rd(b + scaler::kCscOpMode);
        if (csc != yuv.csc[0]) return fail(C::pipeOpMode, side, csc, yuv.csc[0]);
      }
      const uint32_t format = hw.rd(b + kSrcFormat);
      const uint32_t wanted = yuvBase.on      ? yuv.format
                              : current.ubwc ? p.ubwcFormat()
                                             : p.format[0] & ~(current.surface && path.alpha ? kFormatAlphaEnable : 0u);
      if (format != wanted) return fail(C::pipeFormat, side, format, wanted);
    }
    return overlay::matchesSingleBase(base, unsigned(path.ctl), [&](uint64_t pa) { return hw.rd(pa); },
                                      0u, overlay::kCursorFetch, why, true);
  }

  // The route check of a cursor request. Reading the route back is about a hundred register reads, so it is done when the route can
  // have changed (routeChanged: the first request, a latch that did not come, a base program of another kind, mixers blanked or
  // revealed, a store of the slices, of the panel's power or of DP), not per request. After a flip of the same program the words that
  // flip wrote are read. The bond is checked by every request: the two links' timing engines run by themselves, so they can leave step
  // with no store of anybody's, and DMA4 spans both. A refusal leaves the epoch unproven: every request reads the whole route until it matches again.
  PianoDpuCursorResult verifyRoute(overlay::RouteRefusal &why)
  {
    using R = PianoDpuCursorResult;
    const uint64_t epoch = __atomic_load_n(&routeEpoch, __ATOMIC_ACQUIRE);   // before the reads: a store during them counts as after
    R result = R::shown;
    if (routeProven != epoch) {
      ++st.routeVerified;
      if (cursorShown.visible() && !overlay::cursorStageReads(hw, path.flushPa() - kCtlFlush, true)) result = R::readback;
      else if (!cursorRoute(&why)) result = R::route;
    } else if (!bondedDirect(&why)) {
      result = R::route;
    } else if (baseMoved) {
      ++st.routeBaseChecks;
      if (!basePlanes(0, &why) || !basePlanes(1, &why)) result = R::route;
    }
    baseMoved = false;
    routeProven = result == R::shown ? epoch : 0;
    if (result != R::shown) ++st.routeMismatches;
    return result;
  }

  // A route refusal: counted under its check, the first one of a check noted with its words.
  void noteRoute(const overlay::RouteRefusal &why)
  {
    RouteCount &slot = routeRefused[unsigned(why.check)];
    ++slot.count;
    if (slot.reason) return;
    slot.reason = why.reason();
    char name[32];
    pianoDpuRouteReasonName(slot.reason, name, sizeof name);
    hw.note("DMA4 cursor route refused: %s: read %08x expected %08x", name, why.read, why.expected);
  }

  CursorResult mapCursor(PianoDpuCursorRequest &r, overlay::CursorTarget &next, bool positionOnly = false)
  {
    constexpr unsigned kCursorAlign = 16;   // SM8750 linear cursor stride and start, DpuFlip::checkCursor
    auto &g = r.glyph;
    if (g.format != kFourccBgra || g.planes > 1) return CursorResult::format;
    const overlay::Rect glyph{r.glyphX, r.glyphY, r.glyphW, r.glyphH};
    if (!g.width || !g.height || g.width > kPianoDpuCursorMaxDim || g.height > kPianoDpuCursorMaxDim ||
        g.rowBytes < g.width * 4 || g.rowBytes > 0xffff || g.rowBytes % kCursorAlign || g.offset % kCursorAlign ||
        !overlay::inside(glyph, uint32_t(g.width), uint32_t(g.height))) return CursorResult::size;
    next.rect = overlay::cursorRect(glyph, r.x, r.y);
    if (!next.visible()) return positionOnly ? CursorResult::size : CursorResult::shown;
    constexpr unsigned maxPages = smmu::kCursorPages - smmu::kGuardPages;
    const uint64_t length = hw.surfaceLength(g), bytes = (g.height - 1) * g.rowBytes + g.width * 4;
    if (!g.memory) return CursorResult::mapping;
    if (length > maxPages * 4096u || g.offset > length || bytes > length - g.offset) return CursorResult::size;
    if (!hw.surfaceDirectCurrent(g, r.glyphSeed)) return CursorResult::mapping;
    const unsigned first = smmu::kSlots, end = first + smmu::kCursorSlots;
    unsigned s = end;
    for (unsigned i = first; i < end; ++i) {
      const auto &w = window(i);
      if (!w.quarantined && w.key == g.surface && w.key2 == g.memory) {
        if (cursorBackingBytes[i - first] != length) return CursorResult::size;
        s = i;
        break;
      }
    }
    if (s == end) {
      if (positionOnly) return CursorResult::mapping;
      for (unsigned i = first; i < end; ++i)
        if (!window(i).quarantined && int(i) != cursorShown.slot && int(i) != rec.cursorHeld) {
          if (!window(i).key) {
            s = i;
            break;
          }
          if (s == end || cursorClock - window(i).used > cursorClock - window(s).used) s = i;
        }
      if (s == end) return CursorResult::mapping;
      auto &w = window(s);
      if (w.key) {
        if (!evictCursor(s)) return CursorResult::mapping;
      }
      const char *why = nullptr;
      if (!hw.surfaceMap(g, pages, maxPages, &w.pages, &w.cookie, &why, true)) return CursorResult::mapping;
      w.key = g.surface;
      w.key2 = g.memory;
      if (!w.pages || uint64_t(w.pages) * 4096 < g.offset + bytes || !mapPages(s, w.pages, &why)) {
        if (!w.quarantined) {
          hw.surfaceRelease(w.cookie);
          w = {};
        }
        return CursorResult::mapping;
      }
    }
    cursorBackingBytes[s - first] = length;
    window(s).used = ++cursorClock;
    const auto &w = window(s);
    if (g.offset + bytes > uint64_t(w.pages) * 4096) return CursorResult::size;
    next.addr = smmu::windowIova(s) + uint32_t(g.offset);
    next.stride = uint32_t(g.rowBytes);
    next.slot = int(s);
    next.seed = r.glyphSeed;
    if (positionOnly) {
      // This request did not wait for a producer. It may touch OUT_XY only.
      // The already installed window owns the glyph and backing reference.
      if (!cursorShown.visible() || cursorShown.slot != next.slot || cursorShown.addr != next.addr ||
          cursorShown.stride != next.stride || cursorShown.seed != next.seed || cursorShown.rect.src != next.rect.src)
        return CursorResult::mapping;
      r.cacheMode = hw.surfaceCacheMode(w.cookie);
      return CursorResult::shown;
    }
    next.pixelsChanged = r.imageChanged || cursorShown.slot != next.slot || cursorShown.addr != next.addr ||
                         cursorShown.stride != next.stride || cursorShown.seed != next.seed;
    const uint64_t start = g.offset + uint64_t(glyph.y) * g.rowBytes;
    const uint64_t span = uint64_t(glyph.h - 1) * g.rowBytes + uint64_t(glyph.x + glyph.w) * 4;
    if (next.pixelsChanged && !hw.surfaceDirectClean(tables.windowL3(s), w.pages, span, start)) return CursorResult::clean;
    if (!hw.surfaceDirectCurrent(g, r.glyphSeed)) return CursorResult::mapping;
    const bool sameSurface = cursorShown.visible() && window(unsigned(cursorShown.slot)).key == g.surface;
    r.newSurface = !sameSurface;
    r.newSeed = sameSurface && next.seed != cursorShown.seed;
    r.cacheMode = hw.surfaceCacheMode(w.cookie);
    return CursorResult::shown;
  }

  static void resetCursorOutcome(PianoDpuCursorRequest &r)
  {
    r.frame.latchTimeAbs = r.frame.latchSeq = 0;
    r.flushed = r.moved = r.newSurface = r.newSeed = false;
    r.cacheMode = r.routeReason = 0;
  }

  // A cursor update that reached PianoDpu while it is not serving (flipFunction's gServing is false): answered "off", like the plain
  // flip path in that state, so the caller falls back to the copy path. The zero-initialised result reads as "shown".
  static CursorResult cursorNotServing(PianoDpuCursorRequest &r)
  {
    resetCursorOutcome(r);
    return r.result = CursorResult::off;
  }

  // withBase: the frame under the cursor goes out in the same flush. The packed desktop in the boot framebuffer has the pointer drawn
  // into its pixels, so no plane shows one over it.
  CursorResult prepareCursor(PianoDpuCursorRequest &r, overlay::CursorTarget &next, bool positionOnly = false, bool withBase = false)
  {
    using R = CursorResult;
    if (!cursorDisplayOn || quarantined() || needsNativeCopy()) return R::paused;
    if ((current.scale.scaled() || scalerStaged) && !current.surface && !withBase) return R::scaled;
    if (state != State::ready || !smmuOn) return R::off;
    // A suspended engine (giveUp) shows no cursor before its quiet time passed.
    if (rec.suspended() && !rearmDue(hw.nowUs())) return R::off;
    if (cursorStaged) return R::readback;
    overlay::RouteRefusal route;
    const R verified = verifyRoute(route);
    if (verified == R::route) {
      noteRoute(route);
      r.routeReason = route.reason();
    }
    if (verified != R::shown) return verified;
    return r.glyph.surface ? mapCursor(r, next, positionOnly) : R::shown;
  }

  CursorResult requestCursor(PianoDpuCursorRequest &r, bool positionOnly = false, UbwcRequest *compressed = nullptr)
  {
    using R = CursorResult;
    resetCursorOutcome(r);
    const bool leased = directBusy();
    const auto refuseCursor = [&](R reason) {
      if (!leased && !positionOnly) clearCursor();
      return r.result = reason;
    };
    if (positionOnly && (r.op != PianoDpuCursorOp::update || r.flipFrame || !r.glyph.surface))
      return r.result = R::mapping;
    if (r.op != PianoDpuCursorOp::update) {
      const bool ok = r.op == PianoDpuCursorOp::clear ? clearCursor() : cursorDisplay(r.op == PianoDpuCursorOp::displayOn);
      r.frame.flushMask = lastLatch.mask;   // the removal's flush (a display op without a visible cursor: none)
      lastLatch.publish(r.frame);
      return r.result = ok ? R::shown : R::readback;
    }
    if (leased && (r.flipFrame || directUncertain)) return r.result = R::direct;
    overlay::CursorTarget next;
    const R prepared = prepareCursor(r, next, positionOnly);
    if (prepared != R::shown) return refuseCursor(prepared);
    const uint32_t mask = overlay::cursorFlush(cursorShown, next);
    const bool moved = overlay::cursorMoved(cursorShown, next, mask);
    if (moved) still.pointerMoved();   // a Bluetooth mouse reaches this driver only here
    r.result = R::shown;
    if (r.flipFrame) {
      auto &base = compressed ? compressed->flip : r.frame;
      if (flipSurface(base, compressed ? compressed->producerComplete : r.producerComplete, &next, &r.result,
                      nullptr, compressed ? &compressed->plane : nullptr) != kPianoDpuFlipShown) {
        const auto reason = base.result == kPianoDpuFlipFault ? R::fault :
                            base.result == kPianoDpuFlipUnderrun ? R::underrun :
                            base.result == kPianoDpuFlipLatch && r.result == R::shown ? R::latch :
                            r.result == R::shown ? R::frame : r.result;
        return refuseCursor(reason);
      }
    } else {
      const Latch l = present(nullptr, 0, false, &next, &r.result);
      r.frame.flushMask = l.mask;   // the cursor's own flush: its pipe's bit, or the mixer stage's with a show or a hide
      l.publish(r.frame);
      if (!l.ok) {
        if (leased) {
          // Refused before its flush: the direct frame is as it was, and cursorStaged keeps the stage words for the next retirement.
          if (l.flushed) directUncertain = directFailed = true;
        } else if (!l.readback) {
          // A latch that did not come: this update is dropped (refused; the plane goes off below and the caller composes the
          // cursor), flips stay on. The glyph it staged stays mapped until a latch of the cursor's pipes has passed.
          if (next.visible()) rec.cursorHeld = next.slot;
          ++st.dropped;
          ++st.cursorDrops;
          troubled("a DMA4 cursor update did not latch", "the update is refused, the frame under it stays", false);
        }
        return refuseCursor(r.result);
      }
      // Latched: the cursor's own flush, which says nothing of the base pipes (the streak stays, latchClean).
    }
    if (mask) {
      const Fault f = r.flipFrame ? Fault{} : fault();   // a flip has read and charged its own
      if (f.owner == FaultOwner::unclear) {
        noteFault(f, "at a DMA4 cursor swap");
        if (leased) directUncertain = directFailed = true;
        else revert("an SMMU fault at a DMA4 cursor swap");
        return refuseCursor(R::fault);
      }
      if (f.owner != FaultOwner::none) chargeFault(f, "at a DMA4 cursor swap");
      if (r.result == R::fault || (f.owner == FaultOwner::panel && smmu::windowAt(f.address) == next.slot)) {
        // The new image's own: the plane goes off (the caller composes the pointer) and its window with it. The frame under it stays.
        if (leased) directUncertain = directFailed = true;
        else if (clearCursor() && next.slot != rec.cursorHeld) evictCursor(unsigned(next.slot));
        return refuseCursor(R::fault);
      }
      if (cfg.underrun && underruns()) {
        ++st.underrunFrames;
        if (leased) directUncertain = directFailed = true;
        // The cursor latched and stays: counted, like a frame's underrun. Only a streak that gives flips up refuses it (the
        // cursor went off with them).
        if (leased || !troubled("an underrun at a DMA4 cursor swap", "the cursor stays on the panel", true)) return refuseCursor(R::underrun);
      }
    }
    r.flushed = mask != 0;
    r.moved = moved;
    return r.result;
  }

  // Explicit step 5, before serving any client.
  bool cursorProbe()
  {
    overlay::RouteRefusal route;
    if (!cursorRoute(&route)) {
      noteRoute(route);
      hw.note("B1b step 5: DMA4 cursor route refused");
      return false;
    }
    constexpr unsigned s = smmu::kSlots;
    auto &w = window(s);
    if (!hw.cursorTestBuffer(pages, smmu::kCursorPages - smmu::kGuardPages, &w.pages, &w.cookie)) {
      hw.note("B1b step 5: DMA4 test glyph allocation failed");
      return false;
    }
    w.key = w.cookie;
    const char *why = nullptr;
    if (!mapPages(s, w.pages, &why)) {
      hw.note("B1b step 5: DMA4 test glyph mapping failed: %s", why);
      if (!w.quarantined) {
        hw.surfaceRelease(w.cookie);
        w = {};
      }
      return false;
    }
    const int32_t positions[] = {overlay::kSeam - 128, overlay::kSeam - 64, kPanelWidth - 64};
    bool pass = true;
    for (int32_t x : positions) {
      const overlay::CursorTarget next{overlay::cursorRect({0, 0, 128, 128}, x, kPanelHeight / 2 - 64),
                                       smmu::windowIova(s), 512, 0, int(s)};
      const Latch l = present(nullptr, 0, false, &next, nullptr);
      if (l.ok) hw.sleepMs(1000);
      const uint32_t f = fsr(), u = underruns();
      hw.note("B1b step 5: DMA4 x=%d %s fsr=%08x underrun=%08x", x, l.ok ? "latched" : "failed", f, u);
      pass = l.ok && !(f & smmu::kFsrFaults) && !u;
      if (!pass) break;
    }
    const bool hidden = clearCursor();
    if (hidden && w.key) {
      if (unmap(s)) {
        hw.surfaceRelease(w.cookie);
        w = {};
      } else {
        w.quarantined = true;
        pass = false;
      }
    }
    return pass && hidden && state == State::ready;
  }

  // The caller has prepared the shadow pixels. Neither a timed-out flip nor
  // a timed-out return to shadow makes either window safe to unwire.
  uint32_t retireDirect(PianoDpuFlipRequest &r, bool keepCursor = false)
  {
    if (!directBusy()) return r.result = kPianoDpuFlipShown;
    const uint32_t pending = (directUncertain ? directFlush : 0) | (cursorStaged ? overlay::kCursorStageFlush : 0);
    const auto base = directBasePlan(pending);
    if (!base.ok || base.baseStage != directStage) return r.result = kPianoDpuFlipIndeterminate;
    // Always try the emergency shadow on a verified route. Retain the leases
    // if the drain and the readback below cannot prove a clean stop.
    underruns();
    static constexpr overlay::CursorTarget hidden{};
    const bool preserve = keepCursor && !directUncertain && !cursorStaged;
    const Latch l = flushLeased(Target{}, directFlush, preserve ? nullptr : &hidden);
    r.latchUs = l.us;
    r.flushMask = l.mask;
    l.publish(r);
    if (!l.ok) return holdDirect(r);
    // The direct frame is over and the answer is Shown: what is found from here on is about the translation, a pin or the streak, and
    // a caller told anything else would keep its lease on a surface no pipe scans.
    r.result = kPianoDpuFlipShown;
    const bool failed = directFailed;
    directEnded();
    if (underruns() && cfg.underrun) ++st.underrunFrames;
    ++st.toBoot;
    const Fault f = fault();
    if (f.owner == FaultOwner::unclear && !unambiguousBank()) {
      // Not known to be our bank: nothing in it is ours to clear or to invalidate. The windows keep their pins.
      noteFault(f, "under a direct frame");
      slots.shown = slots.pending = -1;
      fail("an SMMU fault under a direct frame, in a bank not known to be ours");
      return r.result;
    }
    // Whoever's it was, that access was terminated and its frame is off the panel. Left recorded, a bank that reads HUPCF back 0
    // terminates every later read of both outputs.
    if (f.owner != FaultOwner::none) chargeFault(f, "under a direct frame");
    // Not acknowledged: the window keeps its pin, out of use, until it is (reclaimWindows).
    reclaimWindows();
    const int left[] = {slots.shown, slots.pending};
    for (const int i : left)
      if (i >= 0 && slots.slot[i].key) evict(unsigned(i));
    slots.shown = slots.pending = -1;
    // The frame that failed is off the panel and its lease back: it cost itself. A streak of them gives flips up like any other.
    if (failed) troubled("a direct frame failed", "the shadow is on the panel", true);
    return r.result;
  }

  // The lease ends and the frame stays (kPianoDpuFlipKeepFrame). No register is written: the pipes go on with the window they have,
  // and that window's own retain and wiring (surfaceMap) last until a later flush has replaced it, so from here it is an ordinary
  // flipped frame. Only for a settled one: with a flush unanswered either window can be the one on the panel.
  uint32_t keepDirect(PianoDpuFlipRequest &r)
  {
    r.latchTimeAbs = r.latchSeq = 0;
    r.latchUs = r.workUs = 0;
    if (quarantined()) return r.result = kPianoDpuFlipIndeterminate;
    if (!directShown || directUncertain || directFailed || cursorStaged || state != State::ready || rec.suspended() ||
        slots.shown < 0 || slots.pending >= 0 || !current.surface)
      return r.result = kPianoDpuFlipOff;
    directEnded();
    return r.result = kPianoDpuFlipShown;
  }

  // The flush a producer's lease ends on: drained (waitDirectLatch), none of its stores refused (KernelHw::store: CTL_FLUSH then reads 0
  // with nothing taken), and both pipes read back t's address. The links count on without any of it, and a pipe still scans the window
  // it had: no latch then, for every caller.
  Latch flushLeased(const Target &t, uint32_t flush, const overlay::CursorTarget *cursor, PianoDpuCursorResult *cursorResult = nullptr,
                    bool flushCursor = false)
  {
    const uint64_t refused = __atomic_load_n(&hw.refusedStores, __ATOMIC_RELAXED);
    Latch l = flushTo(t, flush, cursor, cursorResult, flushCursor);
    if (!l.ok) return l;
    l.ok = __atomic_load_n(&hw.refusedStores, __ATOMIC_RELAXED) == refused;
    if (!t.ubwc)   // tiles: flushTo has read every word back
      for (unsigned i = 0; i < path.count; ++i) {
        const auto &p = path.pipe[i];
        const uint64_t b = kMdp + kPipes[p.pipe].base;
        l.ok &= hw.rd(b + kSrc0Addr) == rectAddress(p.offset[0], t) && (!p.multirect || hw.rd(b + kSrc1Addr) == rectAddress(p.offset[1], t));
      }
    if (l.ok) return l;
    l.readback = true;
    routeChanged();
    hw.note("a direct frame's flush %08x is not what the pipes hold: the leases stay", l.mask);
    return l;
  }

  // The boot framebuffer is on both pipes and both links drained the frame before it (flushLeased): no pipe fetches a window any more,
  // so every producer has its surface back, whatever the checks after it say of the panel or the translation. By slot, not by shown and
  // pending: that same latch forgets both after a toBoot that was dropped (bootPending). A window keeps its pin and mapping until its
  // TLB invalidation is acknowledged.
  void directEnded()
  {
    for (const auto &slot : slots.slot)
      if (slot.cookie) hw.surfaceLease(slot.cookie, nullptr);
    directShown = directUncertain = directFailed = false;
  }

  // A flush that carried a direct frame, or replaces one, has no clean answer: the pipes can still fetch either window.
  uint32_t holdDirect(PianoDpuFlipRequest &r)
  {
    directUncertain = directFailed = true;
    return r.result = kPianoDpuFlipIndeterminate;
  }

  // A refusal before the flush: no register points at the window mapped for this frame (slot, -1: none), which is let go or keeps its
  // pin while its TLB invalidation is not acknowledged, and the display is what it was: the frame on it is still served. Unless an
  // ordinary flush with no answer yet can still put this very memory on the panel (slots.pending, rec.held). The caller drops its lease
  // with the refusal, so that window takes the lease over until the shadow has drained it: Indeterminate asks the caller for that.
  uint32_t rejectDirect(PianoDpuDirectRequest &request, int slot, uint32_t reason)
  {
    auto &r = request.flip;
    const auto reachable = [&](int i) { return i == slots.pending || (rec.held & (1u << i)); };
    if (slot >= 0 && slot != slots.shown && !reachable(slot)) {
      hw.surfaceLease(slots.slot[slot].cookie, nullptr);
      evict(unsigned(slot));
    }
    bool kept = false;
    for (int i = 0; i < int(smmu::kSlots); ++i) {
      const smmu::Slot &w = slots.slot[i];
      if (!w.cookie || !reachable(i) || w.key2 != r.memory) continue;
      hw.surfaceLease(w.cookie, request.lease);
      kept = true;
    }
    directUncertain |= kept;
    return r.result = kept ? kPianoDpuFlipIndeterminate : reason;
  }

  // The surveyed desktop's plan with the firmware's blend words, its halves those of a desktop of the given size.
  overlay::Plan sizedBase(overlay::BaseSize size) const
  {
    auto base = cursorBase;
    if (size.scaled())
      for (unsigned side = 0; side < 2; ++side) base.base[side] = overlay::baseRect(side, size);
    return base;
  }

  overlay::Plan directBasePlan(uint32_t allowedPending = 0)
  {
    if (!directCounterVerified || !path.ok || path.ctl < 0 || path.count != 2 || cfg.flush || !bondedDirect()) return {};
    const bool pendingCursor = (allowedPending & ~overlay::kCursorFlush) && cursorStaged;
    const bool pendingBase = allowedPending & path.flushMask;
    const uint64_t ctl = path.flushPa() - kCtlFlush;
    const auto read = [&](uint64_t pa) {
      const uint32_t value = hw.rd(pa);
      if (!pendingCursor) return value;
      // A failed cursor write or latch can leave either state in the shadow
      // registers. Mask only the DMA4 state our retirement flush will remove.
      if (pa == ctl + kCtlFetchActive || pa == ctl + kCtlPipeActive) return value & ~overlay::kCursorFetch;
      const uint64_t source = kMdp + kLmBase + lmStage(overlay::kCursorStage) + kLmFgSrcSel;
      return pa == source || pa == source + kLmStride ? overlay::withoutCursor(value) : value;
    };
    const uint32_t selector = 0x4140;
    unsigned stage = 0;
    const uint64_t lm = kMdp + kLmBase;
    if (read(lm + kLmBgSrcSel) != selector) {
      while (stage < kLmStages && read(lm + lmStage(stage) + kLmFgSrcSel) != selector) ++stage;
      if (stage == kLmStages) return {};
      ++stage;
    }
    // The plan the pipes and mixers must hold: the staged video's (its source-split geometry), or the BGRA base.
    const bool liveCursor = cursorShown.visible() && !pendingCursor;
    const uint32_t reserved = liveCursor || pendingCursor ? overlay::kCursorFetch : 0;
    const auto held = [&](overlay::BaseSize size) -> overlay::Plan {
      auto plan = yuvBase.on && yuvBase.plan.baseStage == stage ? yuvBase.plan : overlay::makePlan({true, stage}, 0, nullptr, size);
      if (liveCursor) overlay::addCursorStage(plan);
      if (overlay::matchesSingleBase(plan, unsigned(path.ctl), read, allowedPending, reserved, nullptr, reserved != 0)) return plan;
      // The surveyed desktop can use the opaque blend words already
      // qualified for DMA4. Still reject a staged source in any idle slot.
      if (yuvBase.on || stage != cursorBase.baseStage) return {};
      plan = sizedBase(size);
      if (liveCursor) overlay::addCursorStage(plan);
      return overlay::matchesSingleBase(plan, unsigned(path.ctl), read, allowedPending, reserved, nullptr, true) ? plan : overlay::Plan{};
    };
    auto base = held(current.scale);
    // current advances only with a latch: a flush without its answer has left the pipes the halves of the frame it staged, and a return
    // that did not latch either the boot framebuffer's.
    if (!base.ok && pendingBase && slots.pending >= 0 && submitted[slots.pending].scale != current.scale)
      base = held(submitted[slots.pending].scale);
    if (!base.ok && pendingBase && current.scale.scaled()) base = held({});
    if (!base.ok) return {};
    // The scaler's bit of the op mode then goes with those halves.
    const uint32_t anyOp = pendingBase && (current.scale.scaled() || (slots.pending >= 0 && submitted[slots.pending].scale.scaled()))
                               ? scaler::kPixelExtensionOverride : 0;
    for (unsigned i = 0; i < 2; ++i) {
      const auto &p = path.pipe[i];
      const uint64_t b = kMdp + kPipes[i].base;
      // The program the pipes hold: the staged video's words or the RGB fetch program.
      const auto &yuv = yuvBase.pipe[i];
      const uint32_t format = yuvBase.on ? yuv.format
                            : current.ubwc ? p.ubwcFormat()
                            : p.format[0] & ~(current.surface && path.alpha ? kFormatAlphaEnable : 0);
      const uint32_t op = yuvBase.on ? scaler::value(yuv.scaler, kOpMode)
                                     : (p.opMode | (current.scale.scaled() ? scaler::kPixelExtensionOverride : 0) |
                                        (current.ubwc ? kOpBwcEnable : 0)) & ~anyOp;
      if (p.pipe != i || p.multirect || p.offset[0]) return {};
      const uint32_t unpack = read(b + kUnpack), liveOp = read(b + kOpMode) & ~(yuvBase.on ? 0u : anyOp);
      // current advances only after the bonded drain. While retiring an unanswered flush the pipes can already
      // contain the pending UBWC program, or the linear program written by a previous shadow attempt.
      if (pendingBase && ubwcStaged && slots.pending >= 0 && submitted[slots.pending].ubwc &&
          unpack == kTileUnpack && liveOp == ((p.opMode | kOpBwcEnable) & ~anyOp)) continue;
      const bool linearPending = current.ubwc && pendingBase && unpack == p.unpack;
      if (!linearPending && unpack != (yuvBase.on ? yuv.unpack : current.ubwc ? kTileUnpack : p.unpack)) return {};
      const bool pendingLinearOp = current.ubwc && pendingBase && liveOp == (p.opMode & ~(kOpBwcEnable | anyOp));
      if (liveOp != op && !pendingLinearOp) return {};
      if (!pendingBase && (read(b + kSrc0Addr) != current.base || read(b + kSrcFormat) != format ||
                              (read(b + kYStride0) & 0xffffu) != current.stride)) return {};
    }
    return base;
  }

  // ------------------------------------------------------------------------------------------ the fullscreen video
  uint32_t hzNow() const
  {
    return framePeriodUs ? uint32_t((1000000ull + framePeriodUs / 2) / framePeriodUs) : modes::kInheritedModeHz;
  }
  Mode modeNow() const
  {
    const unsigned hz = hzNow();
    for (const Mode &m : modes::kPanelModes)
      if (m.hz == hz) return m;
    const Mode family = modes::familyMode(hz);   // the idle refresh's
    return family.hz ? family : kModes[1];
  }
  // What the clock of the rate in force cannot carry is refused (kPianoDpuFlipScale) and composed by the CPU.
  bool scaleClockOk(overlay::BaseSize size) const { return size.height <= scaleRows(modeNow()); }
  // What a frame fetches beyond the base vote (DpuBandwidth.h scanoutAvgKBps: a panel line at the line rate, 20 % margin): a scaled
  // desktop its own longer lines and further rows, a video both its planes.
  uint32_t fetchKBps(const Target &t) const
  {
    if (t.video.scaled()) return modes::videoFetchKBps(t.video.width, t.video.height, hzNow());
    if (!t.scale.scaled()) return 0;
    const Mode m = modeNow();
    const uint32_t rows = t.scale.height > kPanelHeight ? t.scale.height : kPanelHeight, base = modes::scanoutAvgKBps(m);
    const uint64_t kbps = uint64_t(t.scale.width) * 4 * modeVtotal(m) * m.hz * 120 / 100 * rows / kPanelHeight / 1000;
    return kbps > base ? uint32_t(kbps - base) : 0;
  }
  // The MM0 vote with that fetch added (kbps; 0: the base vote alone). False when the vote was not acknowledged: the caller keeps the
  // order up before the flip that stages it, down after the flip that removes it (flushTo).
  bool voteVideo(uint32_t kbps)
  {
    if (kbps == videoVotedKBps) return true;
    if (cfg.videoVote && !cfg.videoVote(hzNow(), kbps)) {
      hw.note("the MM0 vote for %u kB/s of a video's or scaled desktop's fetch was not acknowledged", kbps);
      return false;
    }
    videoVotedKBps = kbps;
    return true;
  }
  // The program the pipes must hold, read back after the flip: SRC_FORMAT, unpack, both plane addresses, pitches, the CSC enable word
  // and every QSEED word of the program (the CSC matrix words are logged for the live gate, not compared).
  bool videoReadback()
  {
    if (!yuvBase.on) return false;
    bool ok = true;
    for (unsigned side = 0; side < 2; ++side) {
      const auto &y = yuvBase.pipe[side];
      const uint64_t b = kMdp + kPipes[side].base;
      const uint32_t format = hw.rd(b + kSrcFormat), csc = hw.rd(b + scaler::kCscOpMode);
      ok &= scaler::read(hw, side) == y.scaler && format == y.format && hw.rd(b + kUnpack) == y.unpack &&
            hw.rd(b + kSrc0Addr) == y.addr[0] && hw.rd(b + kSrc1Addr) == y.addr[1] && hw.rd(b + kYStride0) == y.ystride0 &&
            csc == y.csc[0];
      if (!videoNoted)
        hw.note("video VIG%u: SRC_FORMAT=%08x CSC=%08x SRC_SIZE=%08x OUT_SIZE=%08x QSEED mode=%08x steps=%08x/%08x chroma=%08x/%08x", side,
                format, csc, hw.rd(b + kSrcSize), hw.rd(b + kOutSize), hw.rd(b + scaler::kMode), hw.rd(b + scaler::kStepX),
                hw.rd(b + scaler::kStepY), hw.rd(b + scaler::kBlock + 0x18), hw.rd(b + scaler::kBlock + 0x1c));
    }
    videoNoted = true;
    return ok;
  }
  // A video request: a 420v surface onto the base VIG pair (docs/drivers/dpu.md, "YUV base plane, increment 2").
  // Any refusal after the video was staged restores the BGRA base program in a flip of its own (the result still
  // names the refusal), so a refused frame never leaves the pipes on a video the caller no longer presents. surface == nullptr: toBoot.
  uint32_t requestVideo(PianoDpuVideoRequest &v)
  {
    auto &r = v.flip;
    v.routeReason = 0;
    r.latchTimeAbs = r.latchSeq = 0;
    r.latchUs = r.workUs = 0;
    if (r.size < sizeof(v) || r.version != kPianoDpuVideoVersion) return r.result = kPianoDpuFlipVersionMismatch;
    if (quarantined()) return r.result = kPianoDpuFlipIndeterminate;
    if (needsNativeCopy()) return r.result = kPianoDpuFlipPaused;
    if (!r.surface) return toBoot(r);
    const auto refuseVideo = [&](uint32_t why) {
      if (videoStaged && !quarantined()) {
        PianoDpuFlipRequest back{};
        toBoot(back);   // BGRA words, CSC off and the base vote's video part down, in the same flip
      }
      if (!videoStaged) voteVideo(0);
      return r.result = why;
    };
    if (state != State::ready || !smmuOn) return refuseVideo(kPianoDpuFlipOff);
    // A suspended engine serves nothing before its quiet time passed (the request that comes then is the re-arm flip).
    if (rec.suspended() && !rearmDue(hw.nowUs())) return refuseVideo(kPianoDpuFlipOff);
    if (directBusy() || scalerStaged || current.scale.scaled()) return refuseVideo(kPianoDpuFlipPlan);
    if (!cursorBase.ok || !directCounterVerified || path.count != 2 || path.pipe[0].pipe != 0 || path.pipe[1].pipe != 1)
      return refuseVideo(kPianoDpuFlipPlan);
    const VideoFrame frame{v.offset1, v.rowBytes1, v.matrix == 1 ? scaler::Matrix::bt601Limited : scaler::Matrix::bt709Limited};
    const Need need = checkVideo(r, frame);
    if (need.result != kPianoDpuFlipShown) return refuseVideo(need.result);
    // The route check is the qualification, first frame and later ones alike: the crossbar, the SMMU bank, the bond and the pipes' own
    // program (the surveyed BGRA words, or the staged video's) exactly as the DMA4 cursor needs them; a visible cursor stays up.
    overlay::RouteRefusal why;
    if (!cursorRoute(&why)) {
      noteRoute(why);
      v.routeReason = why.reason();
      return refuseVideo(kPianoDpuFlipPlan);
    }
    if (!videoStaged) {
      // The first frame saves the inherited QSEED words for the way back; a scaler the firmware left on is not ours to restore.
      for (unsigned side = 0; !scalerSaved && side < 2; ++side)
        if (hw.rd(kMdp + kPipes[side].base + scaler::kMode) & scaler::kEnabled) return refuseVideo(kPianoDpuFlipPlan);
      saveScaler();
      underruns();
    }
    // Up before the flip that stages it (or grows it).
    const uint32_t kbps = modes::videoFetchKBps(uint32_t(r.width), uint32_t(r.height), hzNow());
    if (kbps > videoVotedKBps && !voteVideo(kbps)) return refuseVideo(kPianoDpuFlipPlan);
    const uint32_t result = flipSurface(r, v.producerComplete, nullptr, nullptr, &frame);
    return result == kPianoDpuFlipShown ? result : refuseVideo(result);
  }

  // The scaler's words as the firmware left them, for the way back, before the first program of ours. One it left on at 1:1 passes the
  // pixels unchanged (cursorRoute takes it too) and is put back like that. False: it scales something, which is not ours to replace.
  bool saveScaler()
  {
    if (scalerSaved) return true;
    for (unsigned side = 0; side < 2; ++side) {
      const uint64_t b = kMdp + kPipes[side].base;
      if ((hw.rd(b + scaler::kMode) & scaler::kEnabled) &&
          (hw.rd(b + kSrcSize) != hw.rd(b + kOutSize) || hw.rd(b + scaler::kStepX) != scaler::kUnityStep ||
           hw.rd(b + scaler::kStepY) != scaler::kUnityStep)) return false;
    }
    for (unsigned side = 0; side < 2; ++side) {
      const auto words = scaler::read(hw, side);
      inheritedScaler[side] = current.ubwc ? rgbScalerWords(side, words, false) : words;
    }
    return scalerSaved = true;
  }

  // Both pipes hold the scaler program of a desktop of that size.
  bool scalerReads(overlay::BaseSize size)
  {
    for (unsigned side = 0; side < 2; ++side) {
      const auto got = scaler::read(hw, side), want = scaler::rgb(side, size, path.pipe[side].opMode);
      unsigned bad = 0;
      if (!scaler::rgbMatches(got, want, &bad)) {
        hw.note("RGB scaler VIG%u readback reg %#x got %08x want %08x", side, scaler::kRegisters[bad], got.value[bad], want.value[bad]);
        return false;
      }
    }
    // Told, not judged: nobody has seen yet whether the filter's memory can be read.
    const uint64_t b = kMdp + kPipes[0].base;
    hw.note("RGB scaler filter: mode %08x, control %08x, words 0/16/32 %08x %08x %08x of %08x %08x %08x", hw.rd(b + scaler::kMode),
            hw.rd(b + scaler::kFilterControl), hw.rd(b + scaler::kFilterBase), hw.rd(b + scaler::kFilterBase + 64),
            hw.rd(b + scaler::kFilterBase + 128), scaler::kFilter.word[0], scaler::kFilter.word[16], scaler::kFilter.word[32]);
    return true;
  }

  uint32_t requestScale(PianoDpuFlipRequest &r, bool prepare)
  {
    r.latchTimeAbs = r.latchSeq = 0;
    r.latchUs = r.workUs = 0;
    if (r.size < sizeof(r) || r.version != kPianoDpuScaleVersion)
      return r.result = kPianoDpuFlipVersionMismatch;
    if (quarantined()) return r.result = kPianoDpuFlipIndeterminate;
    if (needsNativeCopy()) return r.result = kPianoDpuFlipPaused;
    if (!cfg.scaler || state != State::ready || rec.suspended()) return r.result = kPianoDpuFlipOff;
    const auto reject = [&](const char *why) {
      if (!scalerRefusalLogged) {
        scalerRefusalLogged = true;
        hw.note("RGB scaler refused: %s; using legacy presentation", why);
      }
      return r.result = kPianoDpuFlipPlan;
    };
    if (directBusy())
      return reject("direct lease still active");
    if (!clearCursor()) return r.result = kPianoDpuFlipIndeterminate;
    if (r.surface || r.width > UINT32_MAX || r.height > UINT32_MAX)
      return reject("invalid splash request");
    const overlay::BaseSize size{uint32_t(r.width), uint32_t(r.height)};
    const uint32_t stride = overlay::scaledStride(size);
    if (!stride || r.rowBytes != stride)
      return reject("geometry, pitch or splash bounds");
    // Asked of a size already on the panel too: the rate can have changed under it. The caller then brings the panel's own size back.
    if (!scaleClockOk(size))
      return reject("the core clock does not carry this size at the panel's rate");
    const Target next{uint32_t(kSplash), stride, false, size};
    if (sameTarget(next, current)) {
      for (unsigned side = 0; side < 2; ++side) {
        const uint64_t pipe = kMdp + kPipes[side].base;
        constexpr uint32_t kModeMask = scaler::kFilterField | scaler::kEnabled;
        if ((hw.rd(pipe + scaler::kMode) & kModeMask) != (scaler::kRgbSeparable8 & kModeMask) ||
            hw.rd(pipe + kSrcSize) != overlay::baseRect(side, size).srcSize() || hw.rd(pipe + kSrc0Addr) != kSplash) {
          revert("the active RGB scaler state was lost");
          return r.result = scalerStaged ? kPianoDpuFlipIndeterminate : kPianoDpuFlipPlan;
        }
      }
      return r.result = kPianoDpuFlipShown;
    }
    const auto base = directBasePlan();
    if (!base.ok)
      return reject("unqualified bonded VIG0/VIG1 crossbar");
    if (!saveScaler()) return reject("the firmware's scaler is not at 1:1");
    if (prepare) return r.result = kPianoDpuFlipShown;

    // Up before the flip that needs it.
    if (fetchKBps(next) > videoVotedKBps && !voteVideo(fetchKBps(next))) return reject("the bandwidth vote was not acknowledged");
    underruns();
    const Latch l = flushTo(next, base.flush);
    r.latchUs = l.us;
    r.flushMask = l.mask;
    l.publish(r);
    if (!l.ok || !settleFault("at a scaled flip")) {   // a frame it replaced can have faulted, the boot framebuffer's own memory not
      revert("the RGB scaler flip did not latch cleanly");
      return r.result = scalerStaged ? kPianoDpuFlipIndeterminate : kPianoDpuFlipLatch;
    }
    slots.shown = -1;
    ++st.toBoot;
    if (!scalerReads(size)) {
      // Only disable the scaler for this boot and restore inherited 1:1 pipe state so direct desktop UBWC flips stay active;
      // escalate to revert only if restoring the hardware state fails to latch cleanly.
      const Latch restore = flushTo(Target{}, base.flush);
      if (restore.ok && !scalerStaged && settleFault("at the RGB scaler restore")) {
        cfg.scaler = false;
        return reject("the RGB scaler register readback differed");
      }
      revert("the RGB scaler register readback differed");
      return r.result = scalerStaged ? kPianoDpuFlipIndeterminate : kPianoDpuFlipPlan;
    }
    for (unsigned side = 0; side < 2; ++side) {
      const auto got = scaler::read(hw, side);
      hw.note("RGB scaler VIG%u: SRC_SIZE=%08x SRC_XY=%08x OUT_SIZE=%08x OUT_XY=%08x PHASE=%08x/%08x OP=%08x",
              side, got.value[0], got.value[1], got.value[2], got.value[3],
              hw.rd(kMdp + kPipes[side].base + scaler::kStepX), hw.rd(kMdp + kPipes[side].base + scaler::kStepY),
              got.value[scaler::kRegisterCount - 1]);
    }
    hw.note("RGB scaler latched: %ux%u pitch %u, CTL%d flush %#x, %u us", size.width, size.height, stride, path.ctl, base.flush, l.us);
    if (cfg.underrun && underruns()) {   // counted like any frame's: it latched and stays
      ++st.underrunFrames;
      countDrop();
      hw.note("recovery: an underrun at a scaled flip: the frame stays; %u in a row of %u", rec.streak, cfg.missStreak);
      if (rec.streak >= missLimit()) watchGiveUp("an underrun at a scaled flip");
      return r.result = quarantined() ? kPianoDpuFlipIndeterminate : needsNativeCopy() ? kPianoDpuFlipPaused : kPianoDpuFlipShown;
    }
    latchClean();
    return r.result = kPianoDpuFlipShown;
  }

  // The size of a frame the scaler brings to the panel's; empty for one of the panel's own, or one no scaler takes.
  static overlay::BaseSize directScale(const PianoDpuFlipRequest &r)
  {
    if (r.width > overlay::kVigMaxLineWidth || r.height > overlay::kVigMaxLineWidth) return {};
    const overlay::BaseSize size{uint32_t(r.width), uint32_t(r.height)};
    return overlay::validBaseSize(size) ? size : overlay::BaseSize{};
  }

  static DirectStamp directStampOf(const PianoDpuDirectRequest &request, const UbwcFrame *ubwc, uint64_t length)
  {
    const auto &r = request.flip;
    DirectStamp d;
    d.valid = true;
    d.offset = r.offset;
    d.rowBytes = r.rowBytes;
    d.width = r.width;
    d.height = r.height;
    d.length = length;
    d.format = r.format;
    d.planes = r.planes;
    if (ubwc) {
      d.modifier = ubwc->modifier;
      d.metaOffset = ubwc->metaOffset;
      d.metaStride = ubwc->metaStride;
      d.metaBytes = ubwc->metaBytes;
      d.dataBytes = ubwc->dataBytes;
    }
    return d;
  }
  // A retained window of the same backing and layout. A slot last mapped by the ordinary flip path carries no stamp: it was
  // listed from the same descriptor, so the first direct frame adopts it without another map.
  bool directCacheHit(unsigned i, DirectStamp &stamp, uint64_t length)
  {
    const smmu::Slot &slot = slots.slot[i];
    if (!slot.key || !slot.cookie || !slot.pages || uint64_t(slot.pages) * 4096 < length || backingBytes[i] != length) return false;
    stamp.generation = hw.surfaceWimgGeneration(slot.cookie);
    return !directStamp[i].valid || directStamp[i] == stamp;
  }

  uint32_t requestDirect(PianoDpuDirectRequest &request, PianoDpuCursorRequest *cursor = nullptr, bool keepCursor = false)
  {
    auto &r = request.flip;
    r.latchTimeAbs = r.latchSeq = 0;
    r.latchUs = r.workUs = 0;
    if (r.size < sizeof(request) || r.version != kPianoDpuDirectVersion) return r.result = kPianoDpuFlipVersionMismatch;
    if (quarantined()) return r.result = kPianoDpuFlipIndeterminate;
    if (needsNativeCopy()) return r.result = kPianoDpuFlipPaused;
    if (!cfg.directScanout) return r.result = kPianoDpuFlipOff;
    if (!r.surface) return retireDirect(r, keepCursor);
    if (directUncertain) return r.result = kPianoDpuFlipIndeterminate;
    if (state != State::ready || !smmuOn || directFailed || rec.suspended())
      return r.result = kPianoDpuFlipOff;
    if (!request.lease || !hw.surfaceDirectProducer(request)) return r.result = kPianoDpuFlipFence;
    const bool hasCursor = request.activeSlots & 2u;
    if (!overlay::singleBaseSwap(request.activeSlots, request.changedSlots, hasCursor)) return r.result = kPianoDpuFlipPlan;
    if (hasCursor && (!cursor || !cursor->glyph.surface)) return r.result = kPianoDpuFlipCursorRefused;
    const UbwcFrame *ubwc = request.plane.modifier ? &request.plane : nullptr;
    // A desktop of another size goes through the pipes' scaler, as rows or as tiles: the decoder comes before it in the pipe.
    const overlay::BaseSize scale = directScale(r);
    const Need need = checkSurface(r, kPianoDpuDirectVersion, ubwc,
                                   scale.scaled() ? Extent{scale.width, scale.height, smmu::kWideBytes} : Extent{});
    if (need.result != kPianoDpuFlipShown) return r.result = need.result;
    if (!scale.scaled() && (r.width != kPanelWidth || r.height != kPanelHeight)) return r.result = kPianoDpuFlipSize;
    // Asked of a size already on the panel too: the rate can have changed under it.
    if (scale.scaled() && (!cfg.scaler || !scaleClockOk(scale))) return r.result = kPianoDpuFlipScale;
    const auto base = directBasePlan();
    if (!base.ok) return r.result = kPianoDpuFlipPlan;
    if (scale.scaled() && !saveScaler()) return r.result = kPianoDpuFlipScale;
    const unsigned most = (scale.scaled() ? smmu::kWidePages : smmu::kSlotPages) - smmu::kGuardPages;
    // The verified route this frame's retirement goes back by, before anything can be in flight or a refusal has to ask for it.
    directFlush = overlay::transition({}, base).flush;
    directStage = base.baseStage;
    if (conflictsWithLiveLayout(r.memory, frameTarget(0, r, ubwc, scale))) return rejectDirect(request, -1, kPianoDpuFlipFormat);
    if (!hw.surfaceDirectCurrent(r, request.seed)) return rejectDirect(request, -1, kPianoDpuFlipStale);

    const uint64_t t0 = hw.nowUs(), length = hw.surfaceLength(r);
    if (need.offset + need.bytes > length || length > uint64_t(most) * 4096)
      return rejectDirect(request, -1, kPianoDpuFlipSize);
    const int old = slots.shown;
    if (old >= 0 && (slots.slot[old].key == r.surface || slots.slot[old].key2 == r.memory))
      return rejectDirect(request, -1, kPianoDpuFlipStale);
    // The swapchain's other frames stay mapped: a window of the same backing and layout is shown again as it is, and the frame
    // on the panel is kept (its lease dropped) for the next frame instead of being unmapped after every latch. A window still
    // pending or held by an unanswered flush is reused as it is too; rejectDirect keeps it mapped, pinned and leased on a refusal.
    const DirectStamp stamp = directStampOf(request, ubwc, length);
    int hit = slots.find(r.surface, r.memory);
    bool cached = false;
    if (hit >= 0) {
      DirectStamp wanted = stamp;
      cached = directCacheHit(unsigned(hit), wanted, length);
      if (cached) {
        directStamp[hit] = wanted;
      } else {
        // Let go, unless a flush that did not latch can still reach it: the victim rule leaves that one alone.
        if (hit != slots.shown && hit != slots.pending && !(rec.held & (1u << unsigned(hit)))) evict(unsigned(hit));
        hit = -1;
      }
    }
    int s = hit;
    if (!cached) {
      // A retained mapping of the same surface for another backing (new pages after a resize) is let go before the new one is
      // mapped. One whose TLB invalidation is not acknowledged keeps its pin, out of use: no reason to refuse another window.
      reclaimWindows();
      for (unsigned i = 0; i < smmu::kSlots; ++i) {
        if (!slots.slot[i].key || slots.slot[i].key != r.surface || slots.slot[i].quarantined) continue;
        if (int(i) == slots.shown || int(i) == slots.pending || (rec.held & (1u << i))) continue;
        evict(i);
      }
      s = slots.victim(rec.held);
      if (s < 0) return rejectDirect(request, -1, kPianoDpuFlipSlots);
    }
    overlay::CursorTarget nextCursor;
    if (hasCursor) {
      resetCursorOutcome(*cursor);
      cursor->result = prepareCursor(*cursor, nextCursor, false, true);
      if (cursor->result != CursorResult::shown) return rejectDirect(request, -1, kPianoDpuFlipCursorRefused);
    }
    const auto index = unsigned(s);
    if (!cached) {
      if (slots.slot[index].key && !evict(index)) return rejectDirect(request, -1, kPianoDpuFlipMemory);
      directStamp[index] = {};
      unsigned count = 0;
      void *cookie = nullptr;
      const char *why = nullptr;
      if (!hw.surfaceMap(r, pages, most, &count, &cookie, &why))
        return rejectDirect(request, -1, kPianoDpuFlipMemory);
      if (uint64_t(count) * 4096 < length) {
        hw.surfaceRelease(cookie);
        return rejectDirect(request, -1, kPianoDpuFlipSize);
      }
      slots.take(index, r.surface, r.memory, cookie, count);
      if (!mapPages(index, count, &why)) {
        if (!slots.slot[index].quarantined) releaseSlot(index);
        return rejectDirect(request, -1, kPianoDpuFlipMemory);
      }
      backingBytes[index] = length;
      cleanEpochs[index] = {};
      DirectStamp made = directStampOf(request, ubwc, length);
      made.generation = hw.surfaceWimgGeneration(cookie);
      directStamp[index] = made;
      st.mapUs += hw.nowUs() - t0;
      ++st.maps;
    }
    // As for any flip: a backing whose pages stayed write-combined since its whole clean needs the barrier alone.
    const auto action = cleanForFlip(index, r, need, true, !cached, true);
    if (action == CleanEpoch::Action::refused)
      return rejectDirect(request, s, kPianoDpuFlipClean);
    if (!hw.surfaceDirectProducer(request))
      return rejectDirect(request, s, kPianoDpuFlipFence);
    if (!hw.surfaceDirectCurrent(r, request.seed))
      return rejectDirect(request, s, kPianoDpuFlipStale);
    if (nextCursor.visible() && !hw.surfaceDirectCurrent(cursor->glyph, cursor->glyphSeed)) {
      cursor->result = CursorResult::mapping;
      return rejectDirect(request, s, kPianoDpuFlipCursorRefused);
    }
    if (ubwc && !pianodpu::ubwc::programDecoder(hw, decoderTold)) return rejectDirect(request, s, kPianoDpuFlipFormat);
    const Target next = frameTarget(index, r, ubwc, scale), before = current;
    // Up before the flip that needs it, down after the flip that no longer does (flushTo).
    if (fetchKBps(next) > videoVotedKBps && !voteVideo(fetchKBps(next))) return rejectDirect(request, s, kPianoDpuFlipScale);
    // Nothing below refuses before the flush but a cursor word that does not read back. The caller holds the lease through this call;
    // the window holds it from here to the latch of the frame after it, or of the shadow.
    const int waiting = slots.pending;
    slots.pending = s;
    hw.surfaceLease(slots.slot[index].cookie, request.lease);
    r.workUs = uint32_t(hw.nowUs() - t0);
    const uint32_t cursorMask = overlay::cursorFlush(cursorShown, nextCursor, hasCursor);
    const bool moved = overlay::cursorMoved(cursorShown, nextCursor, cursorMask);
    submitted[index] = next;
    const auto l = flushLeased(next, directFlush, &nextCursor, hasCursor ? &cursor->result : nullptr, hasCursor);
    r.latchUs = l.us;
    r.flushMask = l.mask;
    l.publish(r);
    if (!l.ok && !l.flushed) {
      slots.pending = waiting;
      return rejectDirect(request, s, kPianoDpuFlipCursorRefused);
    }
    if (!l.ok || !settleFault("at a direct flip", s) || (ubwc && ubwcError()) || underruns() || !hw.surfaceDirectProducer(request))
      return holdDirect(r);
    if (scale.scaled() && !sameProgram(before, next)) {
      if (!scalerReads(scale)) {   // the shadow, and the caller composes from here on
        cfg.scaler = false;
        hw.note("RGB scaler off for the boot: a desktop's program did not read back");
        return holdDirect(r);
      }
      hw.note("RGB scaler scans the desktop out: %ux%u %s pitch %u in %llu bytes, window %d iova %#x, fetch vote +%u kB/s, %u us",
              scale.width, scale.height, next.ubwc ? "tiles" : "rows", next.stride, (unsigned long long)length, s, next.base,
              videoVotedKBps, l.us);
    }

    slots.shown = s;
    slots.pending = -1;
    directShown = true;
    // The previous frame stays mapped for the swapchain's next frame; its producer lease ends with this latch (NativeAdrenoVm
    // keeps two display lease slots: the frame shown and the one being staged).
    if (old >= 0 && old != s && slots.slot[old].cookie) hw.surfaceLease(slots.slot[old].cookie, nullptr);
    if (hasCursor) {
      cursor->flushed = cursorMask != 0;
      cursor->moved = moved;
    }
    latchClean();
    ++st.flips;
    st.recordCleanShown(action);
    return r.result = kPianoDpuFlipShown;
  }

  // Tiles or flags the decoder could not read: told, counted and cleared, so that the next check answers for the next frames.
  bool ubwcError()
  {
    bool error = false;
    for (unsigned i = 0; i < path.count; ++i) {
      const Pipe &pipe = kPipes[path.pipe[i].pipe];
      const uint32_t status = hw.rd(kMdp + pipe.base + kUbwcError);
      if (status & ~kUbwcErrorClear) {
        if (st.decodeErrors < 8 || st.decodeErrors % 1000 == 0) hw.note("%s: UBWC decode error status %08x", pipe.name, status);
        hw.wr(kMdp + pipe.base + kUbwcError, kUbwcErrorClear);
        error = true;
      }
    }
    st.decodeErrors += error;
    return error;
  }

  // The watch while a surface is shown (the caller's thread, every cfg.watchS). Also the summary.
  void watch()
  {
    if (quarantined()) return;
    if (state == State::ready && (slots.shown >= 0 || current.scale.scaled() || cursorShown.visible())) {
      if (current.ubwc) shownFaults += ubwcError();
      const bool known = settleFault("while a surface was shown"), faulted = shownFaults;
      const uint32_t u = underruns();
      shownFaults = 0;
      if (!known) {
        if (directBusy()) directUncertain = directFailed = true;   // the return's to settle: only it ends the lease
        else watchRevert("an SMMU fault while a surface was shown");
      } else if (faulted || (cfg.underrun && u)) {
        if (cfg.underrun && u) hw.note("watch: underrun %08x while a surface was shown", u);
        if (directBusy()) directUncertain = directFailed = true;
        // The surface fetches the same every frame: one underrun in a check is counted (a burst elsewhere in the system), the
        // second check in a row with one gives flips up for a while.
        else if (++watchUnderruns < kWatchUnderruns) {
          if (cfg.underrun && u) ++st.underrunFrames;
          hw.note("recovery: the watch's %s %u in a row is counted; the surface stays", faulted ? "fault" : "underrun", watchUnderruns);
        } else watchGiveUp(faulted ? "a fault while a surface was shown" : "an underrun while a surface was shown");
      } else watchUnderruns = 0;
    }
    summary(false);
  }
  static constexpr uint32_t kWatchUnderruns = 2;
  bool watching() const
  {
    return !quarantined() && state == State::ready && (slots.shown >= 0 || current.scale.scaled() || current.video.scaled() || cursorShown.visible()) && cfg.watchS;
  }

  bool finishNativeCopy()
  {
    if (quarantined()) return false;
    if (!needsNativeCopy()) return true;
    // The native geometry latched with the mixers blank. Check the fetch
    // address and pitch as well as the restored scaler words before revealing it.
    bool native = sameTarget(current, Target{});
    for (unsigned side = 0; side < 2; ++side) {
      const uint64_t pipe = kMdp + kPipes[side].base;
      native &= hw.rd(pipe + kSrc0Addr) == kSplash && (hw.rd(pipe + kYStride0) & 0xffffu) == kSplashStride &&
                scaler::read(hw, side) == inheritedScaler[side];
    }
    if (!native || !setMixerBlank(false)) {
      quarantine();
      return false;
    }
    __atomic_store_n(&nativeCopyPending, false, __ATOMIC_RELEASE);
    return true;
  }

  // The record of one latched flip of a new surface, after its fault and underrun checks. The line and the
  // time are read next to each other (a reader takes the wake-up delay out with the line), then the frame.
  void ringFlip(uint32_t frameBefore, uint32_t lineBefore, const Latch &l, uint64_t work)
  {
    const uint32_t lineAfter = intf(1, kIntfLineCount);
    const uint64_t us = hw.nowUs();
    const uint32_t frameAfter = frames();
    const uint32_t h = intf(1, kIntfHsyncCtl) >> 16, period = intf(1, kIntfVsyncPeriod);
    __atomic_store_n(&ring.lines, h ? period / h : 0, __ATOMIC_RELAXED);
    ring.record(flipring::Entry{us, frameBefore, frameAfter, flipring::line16(lineBefore), flipring::line16(lineAfter), l.us,
                                work > UINT32_MAX ? UINT32_MAX : uint32_t(work), l.irqs});
  }
  // piano-dpu-cadence: one latched flip of a new surface at latchedUs (just after its latch: the presented time to within the wake-up),
  // whose request reached the flip at arrivedUs (after the caller's GPU fence wait): arrive = arrivedUs - the previous latch, so a
  // late frame (the producer's) and a slow flip (map, clean, the latch wait: ours) tell apart.
  void cadenceFlip(uint64_t latchedUs, uint64_t arrivedUs, uint64_t cleanUs, uint64_t latchUs, uint64_t workUs)
  {
    if (!cad.windowStartUs) cad.reset(latchedUs);
    if (cad.lastLatchUs) {
      const uint64_t d = latchedUs - cad.lastLatchUs;
      if (d < Cadence::kGapUs) {
        cad.interval.add(d);
        if (arrivedUs >= cad.lastLatchUs) cad.arrive.add(arrivedUs - cad.lastLatchUs);
      } else {
        ++cad.gaps;
      }
    }
    cad.lastLatchUs = latchedUs;
    ++cad.flips;
    cad.clean.add(cleanUs);
    cad.latch.add(latchUs);
    cad.work.add(workUs);
    cadenceReport(false);
  }
  // "cadence N:" every cfg.cadenceS s with flips in it (or force with any): the intervals' percentiles and bands, new frames per second;
  // then "cadence N cpu:": the clean's, the latch wait's, the CPU part's and the arrival's percentiles. Values in us; bands <=9.5,
  // 9.5-12.5, 12.5-18, 18-26, 26-35, >35 ms.
  void cadenceReport(bool force)
  {
    const uint64_t now = hw.nowUs();
    if (!cfg.cadenceS || !cad.windowStartUs || !cad.flips) return;
    const uint64_t span = now - cad.windowStartUs;
    if (!force && span < uint64_t(cfg.cadenceS) * 1000000) return;
    uint64_t band[6];
    cad.interval.bands(band);
    const Hist &i = cad.interval;
    // Two lines, each well under the console's 256-byte line (gpu-hz120-1: one 400-byte line lost its tail on the console).
    ++cad.lines;
    hw.note("cadence %llu: %llu ms: %llu flips (%llu.%01llu/s), %llu again, %llu gaps; iv n %llu p50 %llu p95 %llu p99 %llu max %llu mean %llu us; "
            "bands %llu/%llu/%llu/%llu/%llu/%llu",
            (unsigned long long)cad.lines, (unsigned long long)(span / 1000), (unsigned long long)cad.flips,
            (unsigned long long)(span ? cad.flips * 1000000 / span : 0), (unsigned long long)(span ? cad.flips * 10000000 / span % 10 : 0),
            (unsigned long long)cad.reshows, (unsigned long long)cad.gaps, (unsigned long long)i.n, (unsigned long long)i.pct(500),
            (unsigned long long)i.pct(950), (unsigned long long)i.pct(990), (unsigned long long)i.maxUs,
            (unsigned long long)(i.n ? i.sumUs / i.n : 0), (unsigned long long)band[0], (unsigned long long)band[1],
            (unsigned long long)band[2], (unsigned long long)band[3], (unsigned long long)band[4], (unsigned long long)band[5]);
    hw.note("cadence %llu cpu: clean p50 %llu p95 %llu; latch p50 %llu p95 %llu; work p50 %llu p95 %llu p99 %llu; arrive p50 %llu p95 %llu "
            "p99 %llu us",
            (unsigned long long)cad.lines, (unsigned long long)cad.clean.pct(500), (unsigned long long)cad.clean.pct(950),
            (unsigned long long)cad.latch.pct(500), (unsigned long long)cad.latch.pct(950), (unsigned long long)cad.work.pct(500),
            (unsigned long long)cad.work.pct(950), (unsigned long long)cad.work.pct(990), (unsigned long long)cad.arrive.pct(500),
            (unsigned long long)cad.arrive.pct(950), (unsigned long long)cad.arrive.pct(990));
    if (cfg.latch2Stage)
      hw.note("cadence %llu latch timer (boot totals): coarse %llu fine %llu overshoots %llu",
              (unsigned long long)cad.lines, (unsigned long long)latchCoarseSleeps, (unsigned long long)latchFineSleeps,
              (unsigned long long)latchCoarseOvershoots);
    cad.reset(now);
  }

  // At most one line per cfg.summaryS, and only when something happened in it (or force).
  void summary(bool force)
  {
    if (force) cadenceReport(true);
    const uint64_t now = hw.nowUs();
    if (!force && (now - st.windowStartUs < uint64_t(cfg.summaryS) * 1000000 || (!st.windowFlips && !st.windowRefused))) return;
    const uint64_t saved = st.copyUs > st.workUs ? st.copyUs - st.workUs : 0;
    hw.note("flips: %llu in the last %llu s (%llu in all: latch mean %llu us max %llu us; %llu shown again; %llu maps mean %llu us; "
            "%llu cleans mean %llu us; %llu back to the boot framebuffer); refused: format %llu planes %llu size %llu stride %llu "
            "align %llu memory %llu slots %llu clean %llu off %llu; copies avoided %llu, CPU time saved ~%llu ms (copies at %llu us mean "
            "minus %llu ms of flip work); vsync interrupts %llu (%s); state %s",
            (unsigned long long)st.windowFlips, (unsigned long long)((now - st.windowStartUs) / 1000000), (unsigned long long)st.flips,
            (unsigned long long)(st.flips ? st.latchUs / st.flips : 0), (unsigned long long)st.latchMaxUs, (unsigned long long)st.reshows,
            (unsigned long long)st.maps, (unsigned long long)(st.maps ? st.mapUs / st.maps : 0), (unsigned long long)st.cleans,
            (unsigned long long)(st.cleans ? st.cleanUs / st.cleans : 0), (unsigned long long)st.toBoot,
            (unsigned long long)st.refused[kPianoDpuFlipFormat], (unsigned long long)st.refused[kPianoDpuFlipPlanes],
            (unsigned long long)st.refused[kPianoDpuFlipSize], (unsigned long long)st.refused[kPianoDpuFlipStride],
            (unsigned long long)st.refused[kPianoDpuFlipAlign], (unsigned long long)st.refused[kPianoDpuFlipMemory],
            (unsigned long long)st.refused[kPianoDpuFlipSlots], (unsigned long long)st.refused[kPianoDpuFlipClean],
            (unsigned long long)st.refused[kPianoDpuFlipOff], (unsigned long long)(st.flips + st.reshows), (unsigned long long)(saved / 1000),
            (unsigned long long)(st.flips + st.reshows ? st.copyUs / (st.flips + st.reshows) : 0), (unsigned long long)(st.workUs / 1000),
            (unsigned long long)hw.irqCount(), hw.irqLive() ? "live" : "polled",
            state != State::ready ? state == State::failed ? "off for the boot (copies)" : "not serving"
                                  : rec.suspended() ? "gave up (copies until a flip latches again)" : "serving");
    st.formatClean([&](auto... args) { hw.note(args...); });
    st.formatRoute([&](auto... args) { hw.note(args...); });
    if (st.dropped || st.underrunFrames || st.faults[0] || st.faults[1] || st.unclearFaults || st.decodeErrors) st.formatRecovery([&](auto... args) { hw.note(args...); }, rec.suspended(), rec.probes);
    st.windowStartUs = now;
    st.windowFlips = st.windowRefused = 0;
  }

  // ------------------------------------------------------------------------------------------------ per-frame recovery
  // The register side of Recovery (the header's Safety). A request whose latch did not come is dropped: the caller first marks
  // what its unanswered flush can still reach (rec.held, rec.cursorHeld), then dropped() puts the software's state back into the
  // registers, counts, reports, and judges the streak. Nothing that a pending flush can reach is unmapped before a latch of those
  // pipes took it (present clears the marks).

  bool suspended() const { return rec.suspended(); }

  // A suspended engine lets a request through once its quiet time passed: that request is the re-arm attempt.
  bool rearmDue(uint64_t now) const { return rec.suspended() && now - rec.silentSinceUs >= rearmWaitUs(cfg.rearmMs, rec.probes); }

  // A flush of the base pipes latched with nothing to report: the streaks of drops and of underruns end here. Only that ends
  // them: a cursor's own latch, or a reshow (no flush at all), says nothing of the base pipes. (Else every frame latching with an
  // underrun, with the cursor moving between two of them, was a streak that never passed one.)
  void latchClean() { rec.streak = 0; watchUnderruns = shownFaults = 0; }

  // After a latch that did not come the registers hold a program software does not show, and the hardware takes it whenever
  // frames flow again. One more bounded flush with what software shows instead: the target current when a frame was in the
  // flush (frame), and the cursor cursorShown when the cursor was. A frame start between two of these writes takes a mix of the
  // dropped program and this one: that is why what the dropped one can reach stays mapped until a latch has taken this one.
  // True: latched, nothing of the dropped request is left in the registers. False: still pending (the marks stay). readback: a
  // word of it did not read back (or the UBWC decoder did not confirm off): the registers are not what software shows.
  Latch settle(bool frame)
  {
    const uint64_t ctl = path.flushPa() - kCtlFlush;
    if (cursorStaged || rec.cursorHeld >= 0) {
      cursorStaged = true;   // the stage words go with this flush, whatever cursorFlush says of an unchanged cursor
      // Every word of the cursor shown, read back here: present sees no change in it and reads none.
      if (cursorShown.visible() && !overlay::cursorPipe(hw, overlay::CursorTarget{}, cursorShown)) return {.ok = false, .readback = true};
      overlay::cursorStage(hw, ctl, cursorShown.visible());
    }
    const overlay::CursorTarget *cursor = cursorStaged ? &cursorShown : nullptr;
    if (!frame) return present(nullptr, 0, false, cursor, nullptr);
    return flushTo(current, scalerStaged || videoStaged ? overlay::makePlan({true, 0}).flush : 0, cursor, nullptr);
  }

  // The streak takes one more drop (a suspended engine has none: its re-arm flips are counted apart).
  void countDrop()
  {
    if (!rec.suspended()) trouble(rec, hw.nowUs(), cfg.missStreak, missWindowMs());
  }

  uint32_t missLimit() const { return cfg.missStreak ? cfg.missStreak : 1u; }

  // The streak's window: the configured one, unless the drops themselves cannot fit in it (a drop takes up to two latch
  // timeouts, its flush and its settle): then that and half a second more.
  uint32_t missWindowMs() const
  {
    const uint64_t own = uint64_t(missLimit()) * 2 * cfg.latchMs + 500;
    return own > cfg.missWindowMs ? uint32_t(own) : cfg.missWindowMs;
  }

  // The log's tail for a drop: the streak, or the re-arm try of a suspended engine.
  void tally(char *out, size_t size) const
  {
    if (rec.suspended()) snprintf(out, size, "re-arm try %u of %u", rec.probes + 1, cfg.rearmTries);
    else snprintf(out, size, "%u in a row of %u", rec.streak, cfg.missStreak);
  }

  // What a dropped or troubled request leaves: true while flips stay on or are suspended, false once they are off for the boot.
  // what names the request as the logs always did.
  bool judged(const char *what)
  {
    if (rec.suspended()) {
      if (++rec.probes < cfg.rearmTries) {
        rec.silentSinceUs = hw.nowUs();   // the quiet time starts again, twice as long
        return true;
      }
      hw.note("recovery: the re-arm flip did not latch either (%u tries): flips off for the boot", rec.probes);
      revert(what);
      return false;
    }
    return rec.streak < missLimit() || giveUp(what);
  }

  // The request whose latch did not come (l): settle, count, report, judge. The result for its caller.
  uint32_t dropped(const char *what, const Latch &l, bool frame)
  {
    const uint64_t t1 = hw.nowUs();
    const Latch s = settle(frame);
    const bool again = s.ok;
    underruns();   // what the dropped frames underran is not the next frame's
    if (frame && again) slots.pending = -1;   // nothing waits to latch any more (else the window stays held with it)
    ++st.dropped;
    if (!frame) ++st.cursorDrops;
    if (again) ++st.settled;
    else ++st.unsettled;
    countDrop();
    char tail[48];
    tally(tail, sizeof tail);
    hw.note("recovery: dropped: %s (flush %08x after %u us): %s in %u us; %s", what, l.flush, l.us,
            again ? "the frame before it latched again" : s.readback ? "NOT sound: its program did not read back"
                                                                     : "NOT settled: what the flush can still reach stays mapped",
            unsigned(hw.nowUs() - t1), tail);
    if (s.readback) {
      // The settle's program is not what the registers hold: they are not what software shows, and cannot be put back (the
      // marks went with a latch, or say nothing of a word refused). The memory safety's, as it is at a flip's own readback:
      // the boot framebuffer back, off for the boot.
      revert("the settle of a dropped request did not read back");
      return kPianoDpuFlipOff;
    }
    return judged(what) ? kPianoDpuFlipLatch : kPianoDpuFlipOff;
  }

  // A frame that latched with an underrun and stays on the panel, a request that latched only at its second flush (latched), or
  // one that could not be given a window: the hardware is not keeping up. detail says which. True while flips go on as they
  // were (nothing was given up: a frame that latched stays on the panel); false once flips were given up or are off for the boot.
  bool troubled(const char *what, const char *detail, bool latched)
  {
    countDrop();
    char tail[56];
    tally(tail, sizeof tail);
    hw.note("recovery: %s: %s; %s", what, detail, tail);
    if (rec.suspended()) {
      // A suspension is taken back by a frame flip (flipSurface): a cursor swap or a removal that latched meanwhile is no
      // re-arm flip and spends none of its tries.
      if (latched) return true;
      judged(what);
      return false;
    }
    if (rec.streak < missLimit()) return true;
    judged(what);
    return false;
  }

  // toBoot's flush did not latch at its second try either: counted, and a storm gives flips up here too. True: the panel does not
  // show the boot framebuffer. False: the give-up's own flush took it (flips suspended): the request stands.
  bool toBootDropped(const Latch &l)
  {
    const char *what = "the flip back to the boot framebuffer did not latch";
    countDrop();
    char tail[56];
    tally(tail, sizeof tail);
    hw.note("recovery: the flip back to the boot framebuffer did not latch (flush %08x after %u us); %s", l.flush, l.us, tail);
    const bool stands = rec.suspended() ? judged(what) : rec.streak < missLimit() || !giveUp(what);
    // The registers hold the boot framebuffer's program, not latched, and the pipes the frame shown until a frame start takes it.
    bootPending = stands && state == State::ready;
    if (bootPending) current = Target{};
    return stands;
  }

  // The flip that took a suspended engine back latched.
  void rearmed(const Latch &l)
  {
    rec.silentSinceUs = 0;
    rec.probes = 0;
    ++st.rearmed;
    latchClean();
    hw.note("recovery: flips back: the re-arm flip latched in %u us", l.us);
  }

  // Flips given up for a while (bounded: the (rearms + 1)-th give-up of a boot is the last): the boot framebuffer back as a
  // revert does it, the windows and the cursor let go, the translation left as it is (the boot framebuffer scans through it at
  // every toBoot). Copies then, until a request latches again after its quiet time. False: off for the boot (the last give-up, or
  // the boot framebuffer did not latch: quarantined, nothing let go).
  bool giveUp(const char *what)
  {
    const uint32_t streak = rec.streak;
    if (rec.gaveUp >= cfg.rearms) {
      hw.note("recovery: %s (%u in a row): the boot's last give-up (%u took): flips off for the boot", what, streak, rec.gaveUp);
      revert(what);
      return false;
    }
    ++rec.gaveUp;
    ++st.gaveUps;
    hw.note("recovery: gave up flips (%u): %s (%u in a row): the pipes back to the boot framebuffer", rec.gaveUp, what, streak);
    const bool hasCursor = cursorShown.visible() || cursorStaged;
    const overlay::CursorTarget hidden;
    const bool leased = directBusy();
    const uint32_t mask = scalerStaged || videoStaged ? overlay::makePlan({true, 0}).flush : leased ? path.flushMask : 0;
    const Latch l = leased ? flushLeased(Target{}, mask, hasCursor ? &hidden : nullptr)
                           : flushTo(Target{}, mask, hasCursor ? &hidden : nullptr);
    if (!l.ok) {
      // A pipe perhaps still scans a leased window: the caller's next return ends that, which a quarantine would refuse for the boot.
      if (leased) directUncertain = true;
      else if (scalerStaged || videoStaged || ubwcStaged || hasCursor) quarantine();
      hw.note("revert: the boot framebuffer did NOT latch (flush %08x after %u us): translation and windows left as they are", l.flush, l.us);
      fail(what);
      return false;
    }
    directEnded();
    if (!settleFault("at the give-up's flush")) {   // the boot framebuffer's own: the translation is not sound
      revert("an SMMU fault at the give-up's flush");
      return false;
    }
    underruns();   // the storm's bits are not the re-arm flip's
    slots.shown = slots.pending = -1;
    rec.held = 0;
    rec.cursorHeld = -1;
    for (unsigned i = 0; i < smmu::kSlots; ++i)
      if (slots.slot[i].key) evict(i);
    for (unsigned i = smmu::kSlots; i < smmu::kSlots + smmu::kCursorSlots; ++i) evictCursor(i);
    hw.withIntrLock([&] {
      writeEn(baseEn | hw.clientVsync() | (still.vblank.enabled ? kVsyncIntf1 : 0u));
    });
    rec.streak = 0;
    rec.probes = 0;
    rec.silentSinceUs = hw.nowUs();
    hw.note("recovery: done in %u us: the boot framebuffer on the panel, the windows acknowledged and released; copies until a flip latches "
            "again (the first is let through after %u ms)", l.us, cfg.rearmMs);
    return true;
  }

  // ------------------------------------------------------------------------------------------------------- the safety
  // No flip from now on (nothing on the panel to undo).
  void fail(const char *why)
  {
    if (state != State::failed) hw.note("B1b off for the boot: %s", why);
    state = State::failed;
    failure = why;
  }
  // The boot framebuffer back, then (once latched) the translation as found and the surfaces let go; flips off for the boot.
  void revert(const char *why)
  {
    hw.note("revert: %s: the pipes back to the boot framebuffer", why);
    fail(why);
    const bool hasCursor = cursorShown.visible() || cursorStaged;
    const overlay::CursorTarget hidden;
    const bool fault = smmuOn && (hw.smmuRd(plan.cb + smmu::kFsr) & smmu::kFsrFaults);
    const bool leased = directBusy();
    const uint32_t mask = scalerStaged || videoStaged ? overlay::makePlan({true, 0}).flush : fault || leased ? path.flushMask : 0;
    const Latch l = leased ? flushLeased(Target{}, mask, hasCursor ? &hidden : nullptr)
                           : flushTo(Target{}, mask, hasCursor ? &hidden : nullptr);
    if (!l.ok) {
      if (leased) directUncertain = true;   // as at a give-up
      else if (fault || scalerStaged || videoStaged || ubwcStaged || hasCursor) quarantine();
      hw.note("revert: the boot framebuffer did NOT latch (flush %08x after %u us): translation and windows left as they are", l.flush, l.us);
      return;
    }
    directEnded();
    if (fault && (!unambiguousBank() || (path.count == 2 && !linearProgram(Target{})))) {
      quarantine();
      hw.note("revert: uncertain fault ownership or splash readback, keeping all pins");
      return;
    }
    slots.shown = slots.pending = -1;
    rec.held = 0;
    rec.cursorHeld = -1;
    const bool restored = smmuStop("revert");
    for (unsigned i = 0; i < smmu::kSlots; ++i) {
      if (!slots.slot[i].key) continue;
      if (restored) releaseSlot(i);
      else evict(i);
    }
    for (unsigned i = smmu::kSlots; i < smmu::kSlots + smmu::kCursorSlots; ++i) {
      auto &w = window(i);
      if (!w.key) continue;
      if (restored || unmap(i)) {
        hw.surfaceRelease(w.cookie);
        w = {};
      } else {
        w.quarantined = true;
      }
    }
    hw.withIntrLock([&] {
      writeEn(baseEn | hw.clientVsync() | (still.vblank.enabled ? kVsyncIntf1 : 0u));
    });
    hw.note("revert: done in %u us: the boot framebuffer on the panel, the translation %s, acknowledged windows released; copies from now on", l.us,
            restored ? "back as found" : "left on (identity)");
  }

 private:
  bool setMixerBlank(bool blank)
  {
    vsyncOn();
    for (const auto &lm : savedMixer) {
      hw.wr(lm.border, blank ? 0 : lm.color0);
      hw.wr(lm.border + (kLmBorder1 - kLmBorder0), blank ? 0 : lm.color1);
      hw.wr(lm.source, blank ? overlay::kNoSource : lm.selector);
    }
    hw.barrier();
    hw.wr(path.flushPa(), (1u << 17) | (1u << kLmFlushBit[0]) | (1u << kLmFlushBit[1]));
    hw.barrier();
    still.afterFlush();
    const auto l = waitDirectLatch(scalerLatchLimitUs());
    vsyncOff();
    routeChanged();
    bool confirmed = l.ok;
    for (const auto &lm : savedMixer)
      confirmed &= hw.rd(lm.source) == (blank ? overlay::kNoSource : lm.selector) &&
                   hw.rd(lm.border) == (blank ? 0 : lm.color0) &&
                   hw.rd(lm.border + (kLmBorder1 - kLmBorder0)) == (blank ? 0 : lm.color1);
    return confirmed;
  }

  // A scaled splash or a video is shown and must leave the panel: the mixers blank first and the copy worker is asked for a
  // native frame (the boot framebuffer's own geometry must not show before the copy is in). False: the blank could not be
  // confirmed (off for the boot, quarantined: nothing else is done).
  bool blankMixers()
  {
    const auto base = yuvBase.on ? cursorBase : directBasePlan();
    if (base.ok) {
      const uint32_t source = base.baseStage ? lmStage(base.baseStage - 1) + kLmFgSrcSel : kLmBgSrcSel;
      for (unsigned side = 0; side < 2; ++side) {
        const uint64_t lm = kMdp + kLmBase + side * kLmStride;
        savedMixer[side] = {lm + source, lm + kLmBorder0, hw.rd(lm + source), hw.rd(lm + kLmBorder0), hw.rd(lm + kLmBorder1)};
      }
    }
    if (!base.ok || !setMixerBlank(true)) {
      fail("scaled watchdog could not confirm blank scanout");
      quarantine();
      return false;
    }
    __atomic_store_n(&nativeCopyPending, true, __ATOMIC_RELEASE);
    return true;
  }

  // The watch's fault of no single output: off for the boot.
  void watchRevert(const char *why)
  {
    if ((current.scale.scaled() || current.video.scaled()) && !blankMixers()) return;
    revert(why);
  }

  // The watch's underrun, the second check in a row: flips given up for a while (the next clean flip takes them back).
  void watchGiveUp(const char *why)
  {
    if ((current.scale.scaled() || current.video.scaled()) && !blankMixers()) return;
    giveUp(why);
  }

  // leased: a direct frame's clean is of its whole backing and refuses a page that is neither write-back nor write-combined.
  CleanEpoch::Action cleanForFlip(unsigned s, const PianoDpuFlipRequest &r, const Need &need, bool producerComplete, bool mapped,
                                  bool leased = false)
  {
    const smmu::Slot &slot = slots.slot[s];
    const uint64_t *ptes = tables.slotL3(s);
    CleanEpoch &epoch = cleanEpochs[s];
    const uint64_t start = hw.nowUs();
    const uint64_t generation = hw.surfaceWimgGeneration(slot.cookie);   // first: CleanEpoch::prepare
    const uint32_t mode = hw.surfaceCacheMode(slot.cookie);
    const CleanReason reason = cleanEligibility(producerComplete, mode, generation);
    if (reason == CleanReason::eligible && epoch.known() && epoch.generation != generation) ++st.cleanRenewed;
    st.cleanCheckUs += hw.nowUs() - start;
    CleanPages attributes{};
    const auto walk = [&] {
      const uint64_t from = hw.nowUs();
      attributes = hw.surfaceAttributes(ptes, slot.pages);
      st.cleanCheckUs += hw.nowUs() - from;
      return attributes.allWriteCombined();
    };
    const auto clean = [&](bool wholeBacking) {
      const uint64_t from = hw.nowUs();
      const bool ok = leased ? hw.surfaceDirectClean(ptes, slot.pages, backingBytes[s])
                             : hw.surfaceCleanPhysical(ptes, wholeBacking ? 0 : need.offset, wholeBacking ? backingBytes[s] : need.bytes);
      st.cleanUs += hw.nowUs() - from;
      if (ok) ++st.cleans;
      else ++st.cleanFailures;
      return ok;
    };
    const auto result = epoch.prepare(reason, generation, walk, clean, [&] { hw.barrier(); });
    if (result.reason != CleanReason::eligible) ++st.cleanReasons[unsigned(result.reason)];
    if (mapped && st.maps <= cfg.detailFlips)
      hw.note("clean map %llu: span %u off %u row %u mode %#x generation %llu WC/other/unknown %u/%u/%u init %u reason %s",
              static_cast<unsigned long long>(st.maps), unsigned(backingBytes[s]), unsigned(r.offset), unsigned(r.rowBytes), mode,
              static_cast<unsigned long long>(generation), attributes.wc, attributes.other, attributes.unknown,
              result.action == CleanEpoch::Action::initialized, cleanReasonName(result.reason));
    return result.action;
  }

  struct SmmuIo {
    Hw &hw;
    uint32_t rd(uint32_t off) { return hw.smmuRd(off); }
    void wr(uint32_t off, uint32_t v) { hw.smmuWr(off, v); }
    void wr64(uint32_t off, uint64_t v) { hw.smmuWr64(off, v); }
    void barrier() { hw.barrier(); }
    void delayUs(uint32_t us) { hw.delayUs(us); }
  };
  bool syncPrimarySlot(SmmuIo &io, unsigned slot, unsigned count)
  {
    bool synced = false;
    hw.withTlbLock([&] {
      synced = sharedContext ? smmu::invalidateLeaves(io, plan, smmu::mappingIova(slot, count), count + smmu::kGuardPages)
                             : smmu::tlbSync(io, plan.cb);
    });
    return synced;
  }
  static const char *routeName(Route r)
  {
    return r == Route::bankOff ? "bank-off" : r == Route::bankOn ? "bank-on" : r == Route::bypass ? "bypass" : r == Route::none ? "none"
           : r == Route::unread ? "unread" : r == Route::fault ? "fault" : r == Route::bankUnread ? "bank unread" : "other";
  }
};

}  // namespace flip
}  // namespace pianodpu
