// SPDX-License-Identifier: GPL-2.0-or-later
// Boot options for the writing slices. The caller supplies the boot-argument readers.
#pragma once
#include "../include/PianoDriverDefaults.h"
#include "../include/PianoDpDisplay.h"
#include <string.h>
#include "DpuIdle.h"
#include "DpuModes.h"
#include "DpuRefresh.h"
#include "PianoDpuFlipClient.h"

namespace pianodpu::slices {

constexpr unsigned kRefreshOff = 0, kRefreshAuto = 1, kRefreshPlan = 2;

struct SliceArgs {
  unsigned level = 0;
  unsigned refresh = kRefreshOff, refreshDb = 1, refreshTest = 0;
  unsigned modeHz = 0;
  bool dynamicRefresh = false;
  bool nativeRefresh = false;
  bool presentationRefresh = false;
  bool directScanout = false;
  refresh::PolicyConfig policy;
  unsigned pcc = 0, profileLevel = 0, pccEncode = 1, pccNegative = 0;
  bool nightShift = false;
  bool pccTest = false;
  int32_t pccTestMilli[3] = {1000, 1000, 1000};
  unsigned panel = 0, panelEngines = 1, panelHs = 0, panelTest = 0;
  bool panelTrace = false, panelVideoOnly = true;
  unsigned panelMode = 1;   // piano-dpu-panel-mode: machdep.piano_dpu_panel's boot value (DpuSlices.cpp)
  unsigned ahbVote = 0;   // piano-dpu-ahb-vote: 1 = the gate's Linux rule for GCC's display AHB (DpuAhbVote.h)
  unsigned still = 0;    // piano-dpu-still=1: lit still frames at 30 Hz (DpuStill.h); machdep.piano_dpu_still changes it live
  unsigned cold = 0;     // piano-dpu-cold=1: the panel's and the MDSS's power goes off in system sleep (DpuCold.h)
  idle::Settings idle;    // piano-dpu-idle-refresh and its parameters (DpuIdle.h); the sysctls change them live

  // Only an actual direct handoff owns the flip path. The worker arms
  // idle at verified 120, holds other selections fixed and parks for sleep.
  const char *idleRefusal(bool directOwnsFlip = false) const
  {
    if (!modesEnabled() || modeHz != modes::kInheritedModeHz) return "needs the M3 120 Hz profile (piano-dpu-modes=120)";
    if (directOwnsFlip) return "direct scanout owns the flip path (piano-dpu-direct-scanout)";
    return nullptr;
  }

  bool modesEnabled() const { return modeHz && !refresh && refreshDb; }
  bool wanted() const { return refresh || modesEnabled() || pcc || panel || nightShift; }
  bool allowsIdleBits(unsigned bits) const { return !(bits & ~idle::kBitsAll); }
  // The DP arena starts on the inherited panel route. The built-in native
  // mode selector can change rates later under the shared flip lock.
  bool fixedPanel() const { return !refresh && !dynamicRefresh && (modeHz == 0 || modeHz == modes::kInheritedModeHz); }
};

template <class ReadNumber, class ReadString>
SliceArgs readStartupArgs(ReadNumber readNumber, ReadString readString)
{
  const auto argNumber = [&](const char *name, uint32_t fallback, uint32_t lo, uint32_t hi) {
    uint32_t v = fallback;
    if (!readNumber(name, &v, sizeof v)) v = fallback;
    return v < lo ? lo : v > hi ? hi : v;
  };
  SliceArgs args;
  args.level = argNumber("piano-dpu", pianoboot::kDefaultDpuLevel, 0, 100);
  char s[32] = {};
  const bool legacyRefresh = readString("piano-dpu-refresh", s, sizeof s) && strcmp(s, "0") != 0;
  if (legacyRefresh) {
    if (!strcmp(s, "auto")) args.refresh = kRefreshAuto;
    else if (!strcmp(s, "plan")) args.refresh = kRefreshPlan;
    else if (!strcmp(s, "60")) args.refresh = 60;
    else if (!strcmp(s, "120")) args.refresh = 120;
  }
  const unsigned refreshDb = argNumber("piano-dpu-refresh-db", 1, 0, UINT32_MAX);
  args.refreshDb = refreshDb > 2 ? 2 : refreshDb;
  // absent default 120 (the installed fixed rate); explicit 0 still means no mode switching (bootModeHz(0) = 0)
  args.modeHz = modes::bootModeHz(argNumber("piano-dpu-modes", 120, 0, UINT32_MAX));
  const unsigned direct = argNumber("piano-dpu-direct-scanout", kPianoDpuDirectDefault, 0, UINT32_MAX);
  const bool builtin = argNumber("native-gop-display-builtin", 1, 0, UINT32_MAX) == 1;
  const unsigned dynamic = argNumber("piano-dpu-dyn-refresh", builtin ? 1 : 0, 0, UINT32_MAX);
  const bool pair = dynamic == 1 && args.modeHz == modes::kInheritedModeHz && args.modesEnabled();
  args.dynamicRefresh = pair && !builtin && refreshDb <= 2;
  args.presentationRefresh = pair && builtin;
  const auto dpStream = pianodpd::streamProfile([&](const char *name, uint32_t fallback) {
    return argNumber(name, fallback, 0, UINT32_MAX);
  });
  args.nativeRefresh = pair && refreshDb <= 2 && dpStream != pianodpd::Stream::pattern;
  args.directScanout = pianoDpuDirectEnabled(direct, args.refresh == kRefreshAuto, !builtin && dynamic == 1, unsigned(dpStream));
  args.refreshTest = argNumber("piano-dpu-refresh-test", 0, 0, 1000);
  args.policy.idleMs = argNumber("piano-dpu-refresh-idle", 1000, 100, 60000);
  args.policy.burstSwaps = argNumber("piano-dpu-refresh-burst", 2, 1, 8);
  args.policy.burstWindowMs = argNumber("piano-dpu-refresh-window", 250, 20, 5000);
  args.policy.dwellMs = argNumber("piano-dpu-refresh-dwell", 200, 50, 60000);
  args.nightShift = argNumber("native-gop-display-night-shift", 1, 0, UINT32_MAX) == 1;
  // Both sources share the worker's composed program. Keep the standalone
  // writer off whenever Night Shift owns DSPP0/1, including during startup.
  args.profileLevel = argNumber("piano-dpu-pcc", args.nightShift ? 1u : 0u, 0, 1);
  args.pcc = args.nightShift ? 0 : args.profileLevel;
  // Light sleep retains the running bonded video path (the lit y12o
  // recovery). Keep the explicit M5 profile's trace and engine selection.
  uint32_t panelArg = 1;
  const bool panelSpecified = readNumber("piano-dpu-panel", &panelArg, sizeof panelArg);
  args.panel = panelArg != 0;
  args.panelTrace = panelSpecified && panelArg == 1;
  // m5ab1 closed the host contention of a CMD_MODE_EN left on after the stopped-host wake: video-only is the default since 2026-11-29
  // (=0 restores the combined mode of m5obs3).
  args.panelVideoOnly = argNumber("piano-dpu-panel-video-only", 1, 0, UINT32_MAX) == 1;
  args.panelMode = argNumber("piano-dpu-panel-mode", 1, 0, UINT32_MAX) & 31u;
  args.ahbVote = argNumber("piano-dpu-ahb-vote", (args.nightShift || args.modesEnabled() || args.panel) && args.level >= 2 ? 1 : 0, 0, 2);
  args.pccEncode = argNumber("piano-dpu-pcc-encode", 1, 0, 1);
  args.pccNegative = argNumber("piano-dpu-pcc-negative", 0, 0, 1);
  memset(s, 0, sizeof s);
  if (readString("piano-dpu-pcc-test", s, sizeof s)) {
    unsigned k = 0, v = 0;
    bool digit = false, ok = true;
    for (const char *c = s;; ++c) {
      if (*c >= '0' && *c <= '9') {
        v = v * 10 + unsigned(*c - '0');
        digit = true;
        if (v > 4000) {
          ok = false;
          break;
        }
      } else if (*c == ',' || !*c) {
        ok &= digit && k < 3;
        if (ok) args.pccTestMilli[k++] = int32_t(v);
        v = 0;
        digit = false;
        if (!*c) break;
      } else {
        ok = false;
        break;
      }
    }
    args.pccTest = ok && k == 3;
  }
  args.panelEngines = argNumber("piano-dpu-panel-engines", panelSpecified ? 1 : 0, 0, 1);
  args.panelHs = argNumber("piano-dpu-panel-hs", 0, 0, 1);
  args.panelTest = argNumber("piano-dpu-panel-test", 0, 0, 1000);
  // The idle refresh: an invalid rate keeps the default (the sysctls refuse one with EINVAL).
  const unsigned idleDefault = args.presentationRefresh ? idle::kBitDark : 0u;
  args.idle.bits = argNumber("piano-dpu-idle-refresh", idleDefault, 0, UINT32_MAX) & idle::kBitsAll;
  args.still = argNumber("piano-dpu-still", 0, 0, 1);
  args.cold = argNumber("piano-dpu-cold", 0, 0, 1);
  args.idle.darkIdleUsesConfiguredRate = args.presentationRefresh;
  const unsigned darkHz = argNumber("piano-dpu-idle-dark-hz", args.idle.darkHz, 0, UINT32_MAX);
  if (idle::validRate(darkHz)) args.idle.darkHz = darkHz;
  args.idle.idleMs = argNumber("piano-dpu-idle-ms", args.idle.idleMs, idle::kMinIdleMs, idle::kMaxIdleMs);
  return args;
}

}  // namespace pianodpu::slices
