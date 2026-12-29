// SPDX-License-Identifier: GPL-2.0-or-later
// Each active mixer needs its own PCC. Compose the profile and requested white point
// before staging either half, with the firmware words as the immutable base.
#pragma once
#include "DpuNightShift.h"
#include "DpuModes.h"

namespace pianodpu::pcc {

// A complete replacement invalidates the previous white-point fit even
// when the new curve cannot be expressed by a diagonal. A short buffer
// supplies no replacement. The caller reports fit.ok independently.
inline bool replaceGamma(State &state, const GammaFit &fit, const void *table, uintptr_t words)
{
  if (!table || words < kGammaWords) return false;
  state.setGamma(fit.ok ? fit.m : identity());
  return true;
}

// A program is bound to the mixers from which the firmware state was
// captured. The bonded links need not have one mixer each.
struct PanelColour : PanelPcc {
  unsigned mask = 0;
};

inline unsigned activeMask(const PanelPcc &) { return kPanelDspps; }
inline unsigned activeMask(const PanelColour &p) { return p.mask; }

inline bool colourRoute(const LivePath &path, unsigned mask)
{
  return path.ok && path.ctl >= 0 && mask && mask < (1u << kDsppCount) && path.lms == mask && path.dspps == mask;
}

template <class Io>
bool captureColour(Io &io, const LivePath &path, PanelColour &base)
{
  if (!colourRoute(path, path.dspps)) return false;
  PanelColour found;
  found.mask = path.dspps;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!(found.mask & (1u << d))) continue;
    auto &p = found.dspp[d];
    p.enabled = io.rd(pccReg(d, 0)) & 1u;
    // Preserve bypass when enabling would expose uncaptured offsets.
    if (!p.enabled && (io.rd(pccReg(d, 4)) || io.rd(pccReg(d, 8)) || io.rd(pccReg(d, 12)))) return false;
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i)
        p.words.w[o][i] = io.rd(pccReg(d, kPccCoef[o][i])) & kPccWordMask;
  }
  base = found;
  return true;
}

inline bool same(const PanelColour &a, const PanelColour &b)
{
  if (a.mask != b.mask) return false;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!(a.mask & (1u << d))) continue;
    if (a.dspp[d].enabled != b.dspp[d].enabled) return false;
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i)
        if (a.dspp[d].words.w[o][i] != b.dspp[d].words.w[o][i]) return false;
  }
  return true;
}

inline PanelColour panelPrograms(const PanelColour &base, const NightShift &night, const Matrix &profile)
{
  if (night.neutral() && isIdentity(profile)) return base;
  PanelColour result;
  result.mask = base.mask;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!(result.mask & (1u << d))) continue;
    Matrix firmware = identity();
    if (base.dspp[d].enabled)
      for (unsigned o = 0; o < 3; ++o)
        for (unsigned i = 0; i < 3; ++i)
          firmware.m[o][i] = pccSignedQ15(base.dspp[d].words.w[o][i]) * 2;
    // Profile in the framebuffer's encoded space first. Keep the signed
    // Night Shift coefficients and independent correction on both halves.
    result.dspp[d] = {pccWords(multiply(night.corrected(firmware), profile), true), true};
  }
  return result;
}

inline uint32_t latchBudget(const LivePath &path, uint32_t timeoutUs)
{
  // Use the timing that actually latched, including rollback and dark VFP.
  const uint32_t frameUs = uint32_t((uint64_t(path.link[0].period) * 1000000 + modes::kPixelClockHz - 1) / modes::kPixelClockHz);
  return timeoutUs < frameUs + 2000 ? frameUs + 2000 : timeoutUs;
}

// Under the flip lock. Never stage over an unanswered flush, including
// when restoring a failed readback. Only verified words advance the cache.
template <class Io>
NightShiftApply applyPanelColour(Io &io, const LivePath &path, const PanelColour &wanted,
                                 PanelColour &last, bool replay, uint32_t timeoutUs)
{
  NightShiftApply update;
  if (!colourRoute(path, wanted.mask) || wanted.mask != last.mask || (!replay && same(wanted, last))) return update;
  const auto flush = ctlReg(unsigned(path.ctl), kCtlFlush);
  if (io.rd(flush)) return update;
  timeoutUs = latchBudget(path, timeoutUs);
  update.attempted = true;
  update.result = applyPrograms(io, path, wanted.dspp, timeoutUs);
  if (update.result.ok) last = wanted;
  else if (!io.rd(flush)) update.restored = applyPrograms(io, path, last.dspp, timeoutUs).ok;
  return update;
}

}  // namespace pianodpu::pcc
