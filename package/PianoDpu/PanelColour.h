// SPDX-License-Identifier: GPL-2.0-or-later
// Piano has one PCC per half. Compose the profile and relative white point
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

inline PanelPcc panelPrograms(const PanelPcc &base, const NightShift &night, const Matrix &profile)
{
  if (isIdentity(profile)) return nightShiftPrograms(base, night);
  PanelPcc result;
  for (unsigned d = 0; d < 2; ++d) {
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
NightShiftApply applyPanelColour(Io &io, const LivePath &path, const PanelPcc &wanted,
                                 PanelPcc &last, bool replay, uint32_t timeoutUs)
{
  NightShiftApply update;
  if (!path.ok || path.ctl < 0 || path.dspps != kPanelDspps || (!replay && same(wanted, last))) return update;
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
