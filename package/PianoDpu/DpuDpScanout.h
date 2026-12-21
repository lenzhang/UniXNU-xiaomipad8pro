// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuHw.h"
#include "DpuDpDma.h"
#include "DpuOverlayPlan.h"
#include "../PianoDp/DpLinkTrain.h"
#include "../PianoDp/DpObserve.h"
#include "../PianoDp/DpExternalModes.h"

namespace pianodpu::dp {

constexpr unsigned kDpIntf = 0;
constexpr unsigned kMaxMixerWidth = 2560;

// A DP pipe is staged on a mixer's first numbered stage under an opaque blend; the base stage blends nothing. The reference never
// blends at a base stage (its stage offset refuses DPU_STAGE_BASE; maxblendstages excludes the base layer) and the panel's live
// paths stage their pipes the same way. The lease saves these mixer words before staging and restores them on the unwind.
constexpr uint32_t kMixerSavedRegs[] = {kLmOpMode, kLmOutSize, kLmBgSrcSel, lmStage(0) + kLmBlendOp, lmStage(0) + kLmConstAlpha};
constexpr unsigned kMixerCoreWords = sizeof kMixerSavedRegs / sizeof kMixerSavedRegs[0];
constexpr unsigned kMixerWords = kMixerCoreWords + kLmStages;
constexpr uint32_t mixerReg(unsigned word)
{
  return word < kMixerCoreWords ? kMixerSavedRegs[word] : lmStage(word - kMixerCoreWords) + kLmFgSrcSel;
}
// A DMA pipe's linear opaque RGB words: SRC_FORMAT (8 bits per component, four unpacked elements, 32 bpp, linear), the B,G,R,X
// unpack pattern, SRC_OP_MODE's pixel-extension override, and the three SW pixel-extension groups (left/right, top/bottom, requested
// pixels). The same words run the panel's cursor on DMA4 (DpuCursorPlan.h); the reference sets the override in every format setup
// and programs the pixel extension for all pipes.
constexpr uint32_t kPipeFormat = 0x236ff, kPipeUnpack = 0x03020001, kPipeOpMode = 1u << 31;
constexpr uint32_t kPipePixelExt[] = {0x100, 0x110, 0x120};
// The stage's blend: the pipe's pixels, none of what is behind them (the panel's overlay base layer's words, DpuOverlayPlan.h).
constexpr uint32_t kPipeStageBlend = pianodpu::overlay::kOpaqueBlend, kPipeStageAlpha = pianodpu::overlay::kFullForegroundAlpha;

struct Occupancy {
  uint32_t ctl = 0, lm = 0, fetch = 0, pp = 0, merge = 0, intf = 0;
  // fetch uses the CTL_FETCH_PIPE_ACTIVE bit numbering.
};

struct Budget {
  // Current non-DP requirements, including the protected panel floor.
  uint64_t reservedAverageBps = 0, reservedPeakBps = 0;
  uint32_t inheritedMdpHz = 0; // actual core rate before acquisition
  uint64_t maxAverageBps = 0, maxPeakBps = 0;
  uint32_t maxMdpHz = 0;
  // SSPPs another owner holds by configuration (CTL_FETCH_PIPE_ACTIVE numbering).
  uint32_t reservedFetch = 0;
  bool canRaiseMdp = false; // provider can raise the core to maxMdpHz and restore it at retirement
  // The primary can retire these pipes in acquire. Honor other CTLs even for these pipes.
  uint32_t yieldablePanelFetch = 0;
};

struct Vote {
  uint64_t activeBps = 0, addedAverageBps = 0, aggregateAverageBps = 0, aggregatePeakBps = 0;
  uint32_t minimumMdpHz = 0, dpPixelHz = 0;
};

// Both heads share one MDP core. Remember the panel's latest acknowledged
// target so detach can remove the DP floor even after a panel mode change.
struct MdpLease {
  uint64_t panelHz = 0;
  uint32_t minimumHz = 0;

  uint64_t target(uint64_t hz) const { return hz < minimumHz ? minimumHz : hz; }
};

struct Connection {
  pianodpd::Sink sink;
  pianodp::DpExternalTiming mode;
  pianodp::DpLink link;
  uint32_t timingId = pianodp::kFirstExternalTimingId; // published ID of the chosen mode
  pianodpd::HeadModes headModes{};                     // supported list + true native size to publish
};

struct Pipeline {
  unsigned ctl = 0, firstLm = 0, merge = 0, count = 0, pipe[2]{};

  uint32_t pipeMask() const
  {
    uint32_t mask = 0;
    for (unsigned i = 0; i < count; ++i) mask |= 1u << pipe[i];
    return mask;
  }
};

struct Timing {
  uint32_t hsync = 0, period = 0, pulse = 0, hctl = 0, vstart = 0, vend = 0, activeVend = 0, polarity = 0;
};

struct Plan {
  Pipeline path;
  Vote vote;
  Timing timing;
  pianodp::DpMsaTu stream;
  uint32_t width = 0, height = 0;
};

struct Frame {
  uint32_t stride = 0, mappedBytes = 0;  // contiguous mapping starting at slotIova(slot), excluding guard pages
};

pianodpd::Result plan(const Connection &, const Occupancy &, const Budget &, Plan &);
// The exact predicate of makeTiming that refuses c (nullptr when admitted); observation only.
// Header-inline on purpose: PianoDp (a separate kext) calls it for its D5 refusal notes, and a kext in the KC may import only from
// the kernel and the libraries, never from another of our kexts (check-kext-imports). Each kext compiles its own copy.
inline bool timingAxisValid(const pianodp::DpExternalAxis &a)
{
  return a.active && a.syncWidth && a.total == uint32_t(a.active) + a.syncWidth + a.backPorch + a.frontPorch;
}

inline const char *timingRefusal(const Connection &c)
{
  const auto &t = c.mode;
  const auto &h = t.horizontal;
  const auto &v = t.vertical;
  const uint32_t framePixels = uint32_t(h.total) * v.total;
  const unsigned vblank = unsigned(v.syncWidth) + v.backPorch + v.frontPorch;
  // SM8750 DP0 uses wide bus for RGB8. Horizontal intervals in the shifted
  // raster must be exactly representable in two-pixel ticks.
  if (!timingAxisValid(h)) return "!validAxis(h)";
  if (!timingAxisValid(v)) return "!validAxis(v)";
  if (h.active > 3840) return "h.active > 3840";
  if (v.active > 2160) return "v.active > 2160";
  if ((h.active | h.total | h.syncWidth) & 1u) return "odd h (h.active | h.total | h.syncWidth) & 1u";
  if (vblank < 24) return "vblank < 24";
  if (t.pixelHz % 1000) return "t.pixelHz % 1000";
  if (t.pixelHz > pianodp::kDpExternalMaxPixelKhz * 1000) return "t.pixelHz > kDpExternalMaxPixelKhz * 1000";
  if (t.pixelHz < uint64_t(framePixels) * 30) return "t.pixelHz < framePixels * 30";
  if (t.pixelHz > uint64_t(framePixels) * 60) return "t.pixelHz > framePixels * 60";
  if (t.refresh16_16 != ((uint64_t(t.pixelHz) << 16) + framePixels / 2) / framePixels) return "t.refresh16_16 mismatch";
  if (c.link.rateKhz > pianodp::kPianoDpMaxRateKhz) return "c.link.rateKhz > kPianoDpMaxRateKhz";
  const pianodp::DpTiming wire{t.pixelHz / 1000u,
    h.active, uint16_t(h.total - h.active), h.frontPorch, h.syncWidth,
    v.active, uint16_t(vblank), v.frontPorch, v.syncWidth, h.positiveSync, v.positiveSync};
  pianodp::DpMsaTu stream;
  if (!pianodp::computeDpMsaTu(wire, c.link, stream)) return "!computeDpMsaTu(wire, c.link)";
  return nullptr;
}

// Synchronous worker callbacks. The owner holds the backend and serializes all
// transactions for this engine. The provider keeps MMIO accessible until release
// succeeds, even after HPD drops. No callback may enter this engine recursively.
struct Backend {
  void *context = nullptr;
  bool (*current)(void *, uint64_t) = nullptr;
  // Supply the protected resource reservations and the concurrent vote ceiling.
  // Also attest that MDSS MMIO can be safely read for the subsequent snapshot.
  bool (*inspect)(void *, const Connection &, Occupancy &, Budget &) = nullptr;
  bool (*read)(void *, uint32_t, uint32_t &) = nullptr; // MDP-relative; false on unavailable read
  bool (*write)(void *, uint32_t, uint32_t) = nullptr; // false if the store was skipped
  void (*barrier)(void *) = nullptr;
  void (*delayUs)(void *, unsigned) = nullptr;

  // Reserve the path, including the sibling LM/PP and shared MERGE_3D. The
  // shared vote owner adds the bandwidth contribution and may raise the MDP core.
  // Preserve the panel clocks and restore the core rate and vote on release. Pin the established
  // SMMU context and map the dedicated slots without changing the panel's
  // translations. Establish PIXEL0 at dpPixelHz, configure P0 from stream and
  // keep mainlink trained. Release must also handle a partial acquire.
  pianodpd::Result (*acquire)(void *, uint64_t, const Plan &) = nullptr;
  // Pin a mapped slot, fence its producer and clean pixels before returning.
  bool (*prepareFrame)(void *, uint64_t, unsigned, Frame &) = nullptr;
  bool (*sendVideo)(void *, uint64_t) = nullptr;
  // Idempotent idle request, also when sendVideo partially failed or HPD fell.
  // Keep PIXEL0 running to allow INTF_0 to stop at the next frame.
  bool (*idle)(void *, uint64_t) = nullptr;
  // Halt the external fetch clients and prove they have drained with timing
  // and link still running. Keep fetch halted through route removal.
  bool (*retireFrames)(void *, uint64_t) = nullptr;
  // Retire pins and mappings, release clocks and vote. False for a staged
  // generation unless its fetch was acknowledged halted and routes removed.
  bool (*release)(void *, uint64_t, bool wasStaged) = nullptr;

  bool valid() const;
};

class Scanout {
 public:
  bool ownsLease() const { return state != State::free; }
  // The SSPPs held by the lease (one bit per kPipes index), including during retirement.
  uint32_t heldPipes() const { return ownsLease() ? active.path.pipeMask() : 0; }
  pianodpd::Result connect(uint64_t generation, const Connection &, const Backend &);
  pianodpd::Result present(uint64_t generation, unsigned slot);
  pianodpd::Result disconnect(uint64_t generation);
  pianodpd::Head head();
  pianodpd::HeadModes headModes() const { return state == State::online ? infoModes : pianodpd::HeadModes{}; }
  // Observation only: the staged INTF_0 words for the online generation (false when not online/stale).
  bool intfWords(uint64_t generation, pianodp::IntfWords &out) const;
  void revoke() { if (state == State::online) state = State::staged; }

 private:
  enum class State : uint8_t { free, acquired, staged, online, retired, stopped, unbound };
  State state = State::free;
  bool videoAttempted = false;
  bool writeFailed = false;
  uint64_t epoch = 0;
  uint32_t muxFlags = 0;
  Backend io;
  Plan active;
  pianodpd::Head info;
  pianodpd::HeadModes infoModes;
  pianodp::DpExternalTiming modeList[pianodp::kMaxExternalTimingModes]{};
  pianodp::IntfWords stagedIntf{};
  // Mixer size, op mode, blending and every source select touched by the lease.
  uint32_t mixer[2][kMixerWords]{};

  bool current() const { return io.current(io.context, epoch); }
  pianodpd::Result unwind(pianodpd::Result error);
  uint32_t read(uint32_t reg) const
  {
    uint32_t value;
    return io.read(io.context, reg, value) ? value : UINT32_MAX;
  }
  void write(uint32_t reg, uint32_t value) { writeFailed |= !io.write(io.context, reg, value); }
  pianodpd::Result inspect(Occupancy &, uint32_t yieldablePanelFetch = 0) const;
  void saveMixers();
  void stage();
  void restoreMixers();
  void route(bool enable);
  void stageFrame(unsigned slot, const Frame &);
  bool flush(bool full);
  bool latch(unsigned slot, const Frame &, uint32_t &frame) const;
  bool stopTiming() const;
};

}  // namespace pianodpu::dp
