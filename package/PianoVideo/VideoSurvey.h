// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoVideo level 1: what the survey reads, in which order, behind which gate, and what the readings say. Portable (host tests in
// tests/video_host.cpp): every hardware access goes through Load, a function of a physical address that returns the 32-bit word
// there. There is no store anywhere in this file, so the survey cannot write to the hardware.
//
// Order: (1) GCC's four video branches (always readable: GCC). (2) VIDEO_CC, only with GCC's video AHB branch on (the clock
// controller's own registers sit behind it): PLL0, the two RCGs and dividers, both GDSCs, every branch. (3) The core's controller
// registers (CPU_CS, WRAPPER, WRAPPER_TZ, AON) only with the controller GDSC (MVS0C) powered and its clocks on (GCC AXI1, MVS0C,
// MVS0C free-running): a load from an unclocked or collapsed block can stall the bus (UniXNU's SM8750 ports hung on exactly that,
// for MDSS). The codec's idle words only with the codec GDSC (MVS0) and its clocks (GCC AXI0, MVS0, MVS0 free-running) on as
// well. Two registers are never loaded: CPU_CS_A2HSOFTINTCLR (write-to-clear) and CPU_IC_SOFTINT (rings the firmware). (4) The
// apps SMMU's entries for streams 0x1940..0x194f and their banks, plus the free stream-match groups and the banks in use (what a
// translating bank for the video core will take). (5) Optionally (carveout level 1), the first words of the firmware carveout:
// memory XNU does not own, loaded through a device mapping.
#pragma once
#include <stdint.h>
#include "VideoHw.h"

namespace pianovideo {

// A hardware-gated branch keeps CLK_OFF asserted while idle even after CLK_ENABLE is set.  Its
// halt bit is meaningful only for a software-controlled branch; HW_CTL plus ENABLE is the
// running/readable state for the former.
inline bool branchOn(uint32_t cbcr) { return (cbcr & kCbcrEnable) && (!(cbcr & kCbcrOff) || (cbcr & kCbcrHwcg)); }
inline bool gdscOn(uint32_t gdscr) { return (gdscr >> 31) & 1u; }   // GDSCR bit 31: PWR_ON

// ------------------------------------------------------------------------------------------------------------- the clocks
struct Clocks {
  uint32_t gccAhb = 0, gccXo = 0, gccAxi0 = 0, gccAxi1 = 0;
  bool ccRead = false;   // VIDEO_CC was loaded
  uint32_t pllMode = 0, pllOpmode = 0, pllState = 0, pllL = 0, pllAlpha = 0;
  uint32_t mvs0RcgCmd = 0, mvs0RcgCfg = 0, ahbRcgCmd = 0, ahbRcgCfg = 0;
  uint32_t mvs0cGdsc = 0, mvs0cGdscCfg = 0, mvs0Gdsc = 0, mvs0GdscCfg = 0;
  uint32_t mvs0c = 0, mvs0cFreerun = 0, mvs0cDiv2 = 0, mvs0 = 0, mvs0Freerun = 0, mvs0FreerunMem = 0, mvs0Div = 0;
  uint32_t ahb = 0, xo = 0, sleep = 0, mvs0Shift = 0, mvs0cShift = 0;
  bool controller = false;   // the controller's registers may be loaded
  bool codec = false;        // the codec's registers may be loaded
  const char *why = "";
};

// (1) GCC's four video branches: always readable.
template <class Load>
void surveyGcc(Clocks &c, Load load, unsigned *loads)
{
  c.gccAhb = load(kGcc + kGccVideoAhb);
  c.gccXo = load(kGcc + kGccVideoXo);
  c.gccAxi0 = load(kGcc + kGccVideoAxi0);
  c.gccAxi1 = load(kGcc + kGccVideoAxi1);
  *loads += 4;
}

// (2) VIDEO_CC behind GCC's video AHB, and the gate for the core. ccLevel 0: VIDEO_CC is not read at all (piano-video-cc=0: the
// fallback if a load there ever stalls).
template <class Load>
void surveyVideoCc(Clocks &c, Load load, unsigned ccLevel, unsigned *loads)
{
  if (!ccLevel) {
    c.why = "VIDEO_CC not read (piano-video-cc=0): the core's state is unknown";
    return;
  }
  if (!branchOn(c.gccAhb)) {
    c.why = "GCC video AHB clock off: VIDEO_CC and the core not read (cold, as nothing before XNU uses the video core)";
    return;
  }
  struct {
    uint32_t off;
    uint32_t *to;
  } const words[] = {
      {kCcPll0, &c.pllMode},           {kCcPll0 + kPllOpmode, &c.pllOpmode}, {kCcPll0 + kPllState, &c.pllState},
      {kCcPll0 + kPllL, &c.pllL},      {kCcPll0 + kPllAlpha, &c.pllAlpha},   {kCcMvs0Rcg, &c.mvs0RcgCmd},
      {kCcMvs0Rcg + 4, &c.mvs0RcgCfg}, {kCcAhbRcg, &c.ahbRcgCmd},           {kCcAhbRcg + 4, &c.ahbRcgCfg},
      {kCcMvs0cGdsc, &c.mvs0cGdsc},    {kCcMvs0cGdsc + kGdscCfg, &c.mvs0cGdscCfg},
      {kCcMvs0Gdsc, &c.mvs0Gdsc},      {kCcMvs0Gdsc + kGdscCfg, &c.mvs0GdscCfg},
      {kCcMvs0cClk, &c.mvs0c},         {kCcMvs0cFreerun, &c.mvs0cFreerun},   {kCcMvs0cDiv2, &c.mvs0cDiv2},
      {kCcMvs0Clk, &c.mvs0},           {kCcMvs0Freerun, &c.mvs0Freerun},     {kCcMvs0FreerunMem, &c.mvs0FreerunMem},
      {kCcMvs0Div, &c.mvs0Div},        {kCcAhbClk, &c.ahb},                  {kCcXoClk, &c.xo},
      {kCcSleepClk, &c.sleep},         {kCcMvs0Shift, &c.mvs0Shift},         {kCcMvs0cShift, &c.mvs0cShift},
  };
  for (const auto &w : words) *w.to = load(kVideoCc + w.off);
  *loads += sizeof words / sizeof words[0];
  c.ccRead = true;
  if (!gdscOn(c.mvs0cGdsc)) {
    c.why = "controller GDSC (MVS0C) collapsed: the core is cold and not read (as expected before any video driver)";
    return;
  }
  if (!branchOn(c.gccAxi1) || !branchOn(c.mvs0c) || !branchOn(c.mvs0cFreerun)) {
    c.why = "controller GDSC on but its clocks (GCC AXI1, MVS0C, MVS0C free-running) are not all on: the core not read";
    return;
  }
  c.controller = true;
  c.codec = gdscOn(c.mvs0Gdsc) && branchOn(c.gccAxi0) && branchOn(c.mvs0) && branchOn(c.mvs0Freerun);
  c.why = c.codec ? "controller and codec powered and clocked: both read"
                  : "controller powered and clocked: its registers read; the codec (MVS0) is off or unclocked: not read";
}

// Both steps, in the kext's order.
template <class Load>
Clocks surveyClocks(Load load, unsigned ccLevel, unsigned *loads)
{
  Clocks c;
  surveyGcc(c, load, loads);
  surveyVideoCc(c, load, ccLevel, loads);
  return c;
}

// PLL0's output (Taycan ELU: XO x (L + alpha / 2^16), 16-bit alpha); 0 with L = 0.
inline uint64_t pllHz(uint32_t l, uint32_t alpha) { return kXoHz * (l & 0xffffu) + kXoHz * (alpha & 0xffffu) / 65536; }
inline bool pllLocked(uint32_t mode) { return mode >> 31; }
inline bool pllRunning(const Clocks &c) { return pllLocked(c.pllMode) && (c.pllOpmode & 7u) == 1; }
struct Rcg {
  bool rootOff, rootEn;
  unsigned source, halfDivider;   // source select; the divider x 2 (CFG 4:0 holds 2 x divider - 1; 0 is bypass, divider 1)
};
inline Rcg rcg(uint32_t cmd, uint32_t cfg)
{
  const unsigned field = cfg & 0x1fu;
  return {bool(cmd >> 31), bool((cmd >> 1) & 1u), (cfg >> 8) & 7u, field ? field + 1 : 2};
}
// The rate mvs0_clk_src produces from its configuration (source 0 XO, 1 PLL0 at the PLL's configured rate), and after the mvs0
// divider (the OPP clock): 0 when the source is unknown.
inline uint64_t mvs0SourceHz(const Clocks &c)
{
  const Rcg r = rcg(c.mvs0RcgCmd, c.mvs0RcgCfg);
  const uint64_t parent = r.source == 0 ? kXoHz : r.source == 1 ? pllHz(c.pllL, c.pllAlpha) : 0;
  return r.halfDivider ? parent * 2 / r.halfDivider : 0;
}
inline uint64_t mvs0Hz(const Clocks &c) { return mvs0SourceHz(c) / ((c.mvs0Div & 0xfu) + 1); }
// The OPP (DT iris_opp_table) a rate is within 2 MHz of, or -1.
inline int oppIndex(uint64_t hz)
{
  for (unsigned i = 0; i < sizeof kOppMHz / sizeof kOppMHz[0]; ++i) {
    const uint64_t mhz = hz / 1000000;
    if (mhz + 2 >= kOppMHz[i] && mhz <= kOppMHz[i] + 2) return int(i);
  }
  return -1;
}
// The table entry a PLL0 configuration is (L and the 16-bit alpha exactly as the table has them), or -1: a rate outside the table.
inline int pllOppIndex(uint32_t l, uint32_t alpha)
{
  for (unsigned i = 0; i < kOppCount; ++i)
    if ((l & 0xffffu) == kPllOppL[i] && (alpha & 0xffffu) == kPllOppAlpha[i]) return int(i);
  return -1;
}

// --------------------------------------------------------------------------------------------------------- the load and its OPP
// The core's clock follows the load (Linux iris_vpu3x_vpu4x_calculate_frequency per instance, summed over the live instances by
// iris_set_clocks, then devfreq's ceil into the OPP table; anything above the top entry is clipped to it). Pure: no hardware here.
// A stream as the formula takes it: its kind (no term of the formula depends on the kind: the cycle counts are the platform's; it
// is carried for the diagnostics), its picture in macroblocks (the SPS picture in 16x16 blocks rounded up: 3840x2160 = 32400, as the
// load admission counts it), its rate in frames per second (0 = not known: 30, Linux's DEFAULT_FPS), the representative access-unit
// size in bytes (0 = unknown: no VSP term), and the decoder's STAGE selection (VideoSession.h's property 0x0300010a).
enum class LoadCodec : uint8_t { Avc, Hevc, Vp9, Av1 };
struct LoadStream {
  LoadCodec codec = LoadCodec::Avc;
  uint32_t mbColumns = 0, mbRows = 0, fps = 0;
  uint32_t auBytes = 0;
  bool stage2 = true;
  uint32_t mbps = 0;  // exact declared load or a measured media-clock estimate
};
constexpr uint32_t kLoadDefaultFps = 30;
inline uint64_t macroblocksPerSecond(const LoadStream &s)
{
  return s.mbps ? s.mbps : uint64_t(s.mbColumns) * s.mbRows * (s.fps ? s.fps : kLoadDefaultFps);
}
constexpr uint64_t kMbCyclesVpp = 200, kMbCyclesFwVpp = 66234, kMbCyclesFw = 489583;   // the pipes: kVppPipes (VideoHw.h)
inline const char *loadCodecName(LoadCodec c)
{
  switch (c) {
  case LoadCodec::Avc: return "avc";
  case LoadCodec::Hevc: return "hevc";
  case LoadCodec::Vp9: return "vp9";
  case LoadCodec::Av1: return "av1";
  }
  return "?";
}
// One stream's vote in Hz (iris_vpu_common.c:467-506). vpp = macroblocks/s x 200 / 4 pipes,
// + max(vpp / 20, fps x 66234), x 1.059 (four pipes), and x 1.05 only for STAGE_2;
// vsp = fps x AU bytes x 8, / 2, x 21 / 20, then x 3 for STAGE_1; fw = fps x 489583.
// The largest of all three wins. Every term uses 64-bit integers in Linux's operation order,
// truncating each division as div_u64 does. Unknown AU size (0) leaves the old max(vpp, fw).
inline uint64_t loadStreamHz(const LoadStream &s)
{
  const uint64_t fps = s.fps ? s.fps : kLoadDefaultFps;
  uint64_t vpp = macroblocksPerSecond(s) * kMbCyclesVpp / kVppPipes;
  const uint64_t fifth = vpp / 20, fwVpp = fps * kMbCyclesFwVpp;
  vpp += fifth > fwVpp ? fifth : fwVpp;
  vpp += vpp * 59 / 1000;
  if (s.stage2) vpp += vpp * 5 / 100;
  uint64_t vsp = fps * uint64_t(s.auBytes) * 8;
  vsp /= 2;
  vsp = vsp * 21 / 20;
  if (!s.stage2) vsp *= 3;
  const uint64_t fw = fps * kMbCyclesFw;
  const uint64_t larger = vpp > vsp ? vpp : vsp;
  return larger > fw ? larger : fw;
}
// The OPP a summed load needs: the first table entry at or above it; above the top entry, the top entry.
inline unsigned oppForLoad(uint64_t hz)
{
  for (unsigned i = 0; i < kOppCount; ++i)
    if (hz <= uint64_t(kOppMHz[i]) * 1000000u) return i;
  return kOppCount - 1;
}

// The bitstream vote uses a bounded per-session statistic rather than relocking the PLL for every AU.
// Linux takes the largest currently queued input and rescales on each input (iris_power.c:100-119); this
// native path instead retains the largest of the last 60 accepted AUs (one second at 60 fps). A large AU
// raises the vote immediately; expiry of the ring entry is its decay. Alternating sizes cannot alternate
// the vote while any large sample remains, and there is at most one down transition per departed maximum.
// observe reports only a crossing of this session's own OPP boundary, the sole per-submit clock trigger.
// Unlike Linux's queued-input maximum, the history includes already consumed AUs for up to 59 successors.
constexpr unsigned kAuSizeWindow = 60;
// Field-reference entry point as well as the small owner below: PianoVideo's direct-fallback host extracts
// NativeOwner without VideoSurvey.h, so the owner carries only this fixed array and these scalar fields.
inline bool observeAuSize(const LoadStream &s, uint32_t bytes, uint32_t *sizes, unsigned &next, unsigned &count,
                          uint32_t &largest, unsigned &lastOpp)
{
  sizes[next] = bytes;
  next = (next + 1) % kAuSizeWindow;
  if (count < kAuSizeWindow) ++count;
  largest = 0;
  for (unsigned i = 0; i < count; ++i)
    if (sizes[i] > largest) largest = sizes[i];
  LoadStream vote = s;
  vote.auBytes = largest;
  const unsigned opp = oppForLoad(loadStreamHz(vote));
  const bool crossed = opp != lastOpp;
  lastOpp = opp;
  return crossed;
}
struct AuSizeWindow {
  uint32_t sizes[kAuSizeWindow] = {};
  unsigned next = 0, count = 0, lastOpp = 0;
  uint32_t largest = 0;

  uint32_t auBytes() const { return largest; }
  bool observe(const LoadStream &s, uint32_t bytes)
  {
    return observeAuSize(s, bytes, sizes, next, count, largest, lastOpp);
  }
  void clear() { *this = AuSizeWindow{}; }
};
// Linux's vpu3x bandwidth table gives the upper vote for each load row.
// Scale the top row for rates above the last tabulated load.
constexpr uint32_t kVideoMemRows = 4;
constexpr uint64_t kVideoMemMbs[kVideoMemRows] = {2073600, 1036800, 486000, 243000};
constexpr uint32_t kVideoMemKbps[kVideoMemRows] = {1608000, 826000, 567000, 294000};
inline uint32_t videoMemKbps(const LoadStream &s)
{
  const uint64_t mbs = macroblocksPerSecond(s);
  if (mbs > kVideoMemMbs[0])
    return uint32_t((mbs * kVideoMemKbps[0] + kVideoMemMbs[0] - 1) / kVideoMemMbs[0]);
  uint32_t kbps = kVideoMemKbps[0];
  for (unsigned i = 1; i < kVideoMemRows && mbs <= kVideoMemMbs[i]; ++i) kbps = kVideoMemKbps[i];
  return kbps;
}

// ---------------------------------------------------------------------------------------------------------- the thermal cap
// The operating point is capped at OPP 0 (240 MHz) while PianoThermal's protection would cap the GPU (VideoPower.h Power::setOpp
// takes the verdict with the load; PianoVideo.cpp gathers the inputs, PianoThermal not being a library of this kext). Pure.
//   die   PianoThermal's protection state as its "ThermalState" property names it (normal, warm, passive, critical), or an
//         incomplete poll (a TSENS sensor without a fresh reading: the GPU is capped on it as on passive and critical) -> capped;
//         normal and warm -> not. No PianoThermal service -> not capped.
//   skin  the GPU's skin band (SkinGuard below: PianoA830's tables and hysteresis over the same reading) would hold the GPU
//         below the top of its table -> capped. A missing or stale reading is not "cool": a cap in place stays, and no cap is put
//         on unknown data.
// The final operating point is the lower of oppForLoad(load) and the cap.
enum class ThermalDie : uint8_t { none, normal, warm, passive, critical, incomplete };
constexpr unsigned kThermalCapOpp = 0;             // the cap: the lowest operating point
constexpr unsigned kThermalNoCap = kOppCount - 1;  // no cap: oppForLoad never returns more than the table's top
inline unsigned thermalOppCap(ThermalDie die, bool skinLimited)
{
  const bool capped = die == ThermalDie::passive || die == ThermalDie::critical || die == ThermalDie::incomplete || skinLimited;
  return capped ? kThermalCapOpp : kThermalNoCap;
}
// What the kext read at one evaluation. skinLimited is SkinGuard's verdict (kept through an unknown reading); skinValid false
// means the reading was unknown, which the note says where a valid one says LIMITED or ok.
struct ThermalCap {
  ThermalDie die = ThermalDie::none;   // none: no PianoThermal service, or none published yet
  bool skinLimited = false;
  bool skinValid = true;
};
constexpr uint32_t kVideoClockThermalMs = 5000;   // the re-evaluation's period
// The re-evaluation runs every kVideoClockThermalMs while an operating point could come down or a cap could lift: a core above
// OPP 0, or a cap in force. At OPP 0 with no cap the tick stops (an open, a close or a PianoThermal message starts it again).
inline bool thermalTickAgain(int opp, int thermalCap) { return opp > 0 || thermalCap >= 0; }

// The driver serializes notification entry, timer entry and cancellation.
// Changing the session count to zero closes both ways of queueing work.
struct ThermalSchedule {
  bool active = false;

  template<class Cancel> void setActive(bool hasSessions, Cancel cancel)
  {
    if (active && !hasSessions) cancel();
    active = hasSessions;
  }

  template<class Queue> void requestEvaluation(Queue queue) const
  {
    if (active) queue();
  }
};
inline const char *thermalDieName(ThermalDie d)
{
  switch (d) {
  case ThermalDie::none: return "none";
  case ThermalDie::normal: return "normal";
  case ThermalDie::warm: return "warm";
  case ThermalDie::passive: return "PASSIVE";     // PianoThermal's own spelling of its two tripped states
  case ThermalDie::critical: return "CRITICAL";
  case ThermalDie::incomplete: return "INCOMPLETE";
  }
  return "?";
}
inline const char *thermalSkinWord(const ThermalCap &t) { return !t.skinValid ? "unknown" : t.skinLimited ? "LIMITED" : "ok"; }
inline const char *thermalCapWord(unsigned cap) { return cap == kThermalCapOpp ? "opp 0" : "none"; }

// -------------------------------------------------------------------------------------------------------- the GPU's skin band
// PianoA830 holds the GPU under a skin band (package/PianoA830/adreno830/A830R3bThermal.h: skinTick and the band walk; MIT, its
// numbers are cited below by line) from PianoThermal's skin reading: the virtual skin sensor (Android's, over the battery, quiet,
// wifi and msm thermistors, the charger's too unless the DSP holds its pin) and the XO thermistor. The video core takes the same
// verdict: capped while that band would hold the GPU below the top of its table. Re-derived here from the same reading, with its
// thresholds and its hysteresis, because PianoVideo is linked to neither PianoA830's guard nor PianoThermal. The reading as
// PianoThermal's "piano-thermal-skin-temps" hands it out (package/include/PianoBoardTemps.h, struct piano_skin_temps), copied
// field by field by the kext:
struct SkinReading {
  bool read = false;                              // the service filled the structure (the version asked for came back)
  bool running = false;                           // its ADC rounds run (PIANO_BOARD_TEMPS_RUNNING)
  uint32_t valid = 0, disabled = 0;               // valid bit i: input i counts (read, at most two periods old); disabled: off for the boot
  int32_t virtualMilli = 0;                       // the virtual skin sensor, milli-C
  uint32_t virtualValid = 0, virtualUsed = 0;     // it is valid, and bit i: input i went into its sum
  int32_t xoMilli = 0;                            // the XO thermistor, milli-C
  uint32_t skinPolicy = 0;                        // 1: the hardware safety envelope (PianoThermal's machdep.piano_cpufreq_skin_policy)
};
constexpr unsigned kSkinBattery = 0, kSkinQuiet = 1, kSkinCharger = 2, kSkinWifi = 3, kSkinMsm = 4, kSkinXo = 5;   // its inputs
// The levels are GMU levels; 14 is the top of the full table (1100 MHz: A830QualificationTop.h Adreno830FulloppMhz), the level a
// band puts on the GPU its ceiling. A band is entered at `on` milli-C and left under `off` (the hysteresis). (A830R3bThermal.h:34-51)
constexpr unsigned kSkinGpuTop = 14, kSkin25Level = 13, kSkinXoLevel = 9, kSkinFaultLevel = 9;
constexpr int32_t kSkin25On = 25000, kSkin25Off = 23000, kSkin45On = 45000, kSkin45Off = 42000;
constexpr int32_t kSkinXoOn = 78000, kSkinXoOff = 70000;
struct SkinBand {
  int32_t on, off;
  unsigned level;
};
constexpr SkinBand kSkinBandsScene[] = {{35000, 33000, 13}, {45000, 43000, 12}, {47000, 45000, 11}, {49000, 47000, 10},
                                        {51000, 49000, 9}, {53000, 51000, 7}, {55000, 53000, 6}};             // the docked table, :44-45
constexpr SkinBand kSkinBandsEnvelope[] = {{42000, 41000, 13}, {43000, 42000, 12}, {44000, 43000, 10}, {44500, 43500, 9},
                                           {45000, 44000, 9}, {47000, 45000, 7}};                           // the envelope, :48-49
constexpr SkinBand kSkinBandsDockedEnvelope[] = {{46000, 44000, 13}, {48000, 46000, 11}, {50000, 48000, 9},
                                                 {53000, 51000, 7}, {56000, 54000, 3}};                     // its docked curve, :50

// The band over successive readings (A830R3bThermal.h:57-131): one selectTable and one tick per reading. Every trip latches, and
// releases only on a valid reading of its own input, so a missing or stale reading changes nothing: a cap in place stays.
class SkinGuard {
 public:
  // Before a tick (selectTable, :57-65). The skin policy in force selects the table: the envelope (1) takes the envelope curve,
  // the docked one in the docked profile; the stock scenes (0) the docked table while machdep.piano_gpu_skin_table reads 1
  // (PianoA830's boot default), else Android's normal one. The profile is machdep.piano_gpu_skin_profile (PianoVideo reads both
  // sysctls by name): 0 (automatic) and 2 the docked envelope, 1 (root's test override) the handheld one; the keyboard cover is
  // not read (owner 2026-12-08: the GPU skin policy does not consider handheld use; PianoA830 91be26554 selectTable). A change
  // keeps the rung the leaving envelope held until a valid reading cools under it (:61-64, :111-112).
  void selectTable(const SkinReading &r, uint32_t boardTable = 1, uint32_t overrideMode = 0)
  {
    if (r.read) envelopePolicy_ = r.skinPolicy == 1;                                                         // :58
    const bool dockedProfile = overrideMode != 1;                                                            // :59
    const uint8_t next = envelopePolicy_ ? uint8_t(dockedProfile ? 3 : 2) : uint8_t(boardTable == 1 ? 1 : 0);  // :60
    if (next != table_) {
      previous_ = next >= 2 && table_ >= 2 ? activeBand() : 0;                                                 // :62
      table_ = next;
    }
  }
  void tick(const SkinReading &r)
  {
    // Which readings count (:95-103): the rounds run; a virtual skin sums its four inputs (the charger's too unless the DSP
    // holds its pin), each valid, and lies in -40..125 C; so must the XO reading.
    const bool running = r.read && r.running;
    constexpr uint32_t required = (1u << kSkinBattery) | (1u << kSkinQuiet) | (1u << kSkinWifi) | (1u << kSkinMsm);   // :96
    const uint32_t all = required | (1u << kSkinCharger);                                                                // :97
    const uint32_t valid = running ? r.valid & ~r.disabled : 0;                                                          // :98
    const bool virtualValid = running && r.virtualValid && r.virtualMilli >= -40000 && r.virtualMilli <= 125000 &&
                              (r.virtualUsed == required || r.virtualUsed == all) && (valid & r.virtualUsed) == r.virtualUsed;
    const bool xoValid = (valid & (1u << kSkinXo)) && r.xoMilli >= -40000 && r.xoMilli <= 125000;                        // :101-102
    valid_ = virtualValid;
    if (virtualValid) {
      skinMilli_ = r.virtualMilli;
      if (skinMilli_ >= kSkin25On) skin25_ = true;            // :106
      else if (skinMilli_ < kSkin25Off) skin25_ = false;
      if (skinMilli_ >= kSkin45On) skin45_ = true;            // :107
      else if (skinMilli_ < kSkin45Off) skin45_ = false;
      walk(kSkinBandsScene, scene_, true);                    // :108
      walk(kSkinBandsEnvelope, envelopeBand_, xoValid);       // :109   an envelope rung is left only with a valid XO reading
      walk(kSkinBandsDockedEnvelope, dockedEnvelope_, xoValid);   // :110
      if (xoValid) {                                           // :111-112 the rung a left envelope still holds: cooled out, or kept
        const SkinBand *rows = previousRows();
        while (previous_ && skinMilli_ < rows[previous_ - 1].off) --previous_;
      }
    }
    if (xoValid) {
      xoMilli_ = r.xoMilli;
      if (xoMilli_ >= kSkinXoOn) xoHot_ = true;               // :115-116
      else if (xoMilli_ < kSkinXoOff) xoHot_ = false;
    }
    // The level the band gives the GPU (:119-123): a band table's rung with the XO trip on top, else the normal scene's two trips.
    unsigned cap = kSkinGpuTop;
    if (table_ >= 1) {
      cap = bandLevel();
      if (xoHot_ && cap > kSkinXoLevel) cap = kSkinXoLevel;
    } else cap = skin45_ || xoHot_ ? kSkinXoLevel : skin25_ ? kSkin25Level : kSkinGpuTop;
    // The verdict over what changed: each valid input can tighten, and a trip is left only by a valid reading of its own.
    if (virtualValid || xoValid) limited_ = cap < kSkinGpuTop;
    // An unknown reading (:124-129): PianoA830 gives the GPU its fault level, and never a looser level than before - from its
    // first round without one, which is how a boot without the ADC runs the GPU at 734 MHz. The video cap takes none of that: its
    // verdict is the band's, so at a first evaluation without a reading nothing is capped.
    if (!(virtualValid && xoValid) && cap > kSkinFaultLevel) cap = kSkinFaultLevel;
    if (!(virtualValid && xoValid) && cap > gpuCap_) cap = gpuCap_;
    gpuCap_ = cap;
  }
  bool limited() const { return limited_; }         // the band would hold the GPU under kSkinGpuTop (kept through an unknown reading)
  bool valid() const { return valid_; }             // the last tick had a usable virtual skin reading
  unsigned gpuCap() const { return gpuCap_; }       // the level PianoA830's rule leaves the GPU (kSkinGpuTop: none)
  unsigned table() const { return table_; }

 private:
  static unsigned levelAt(const SkinBand *rows, uint8_t index) { return index ? rows[index - 1].level : kSkinGpuTop; }
  static const SkinBand *rowsOf(uint8_t table)
  {
    return table == 3 ? kSkinBandsDockedEnvelope : table == 2 ? kSkinBandsEnvelope : kSkinBandsScene;
  }
  // (:77-81) in at `on`; out under `off`, when the input that may release it is valid.
  template <unsigned N>
  void walk(const SkinBand (&rows)[N], uint8_t &index, bool canRelease) const
  {
    while (index < N && skinMilli_ >= rows[index].on) ++index;
    while (canRelease && index && skinMilli_ < rows[index - 1].off) --index;
  }
  uint8_t activeBand() const { return table_ == 3 ? dockedEnvelope_ : table_ == 2 ? envelopeBand_ : scene_; }  // :69
  // (:70) the envelope a left rung is still held by: the docked curve under its table, the envelope under any other.
  const SkinBand *previousRows() const { return table_ == 3 ? kSkinBandsDockedEnvelope : kSkinBandsEnvelope; }
  // (:71-76) the active table's rung, or the tighter level a left envelope still holds.
  unsigned bandLevel() const
  {
    const unsigned cap = levelAt(rowsOf(table_), activeBand());
    const unsigned held = levelAt(previousRows(), previous_);
    return previous_ && held < cap ? held : cap;
  }
  bool envelopePolicy_ = false;   // the stock scenes until a reading says which policy is in force
  uint8_t table_ = 0;             // 0 Android's normal scene, 1 the docked table, 2 the envelope, 3 its docked curve
  uint8_t scene_ = 0, envelopeBand_ = 0, dockedEnvelope_ = 0, previous_ = 0;   // the rung each band holds
  bool skin25_ = false, skin45_ = false, xoHot_ = false;
  int32_t skinMilli_ = 0, xoMilli_ = 0;
  bool valid_ = false, limited_ = false;
  unsigned gpuCap_ = kSkinGpuTop;
};
inline const char *gdscState(uint32_t gdscr)
{
  if (gdscOn(gdscr)) return (gdscr >> 1) & 1u ? "on, hardware-controlled" : "on";
  return gdscr & 1u ? "off (software collapse)" : (gdscr >> 1) & 1u ? "off, hardware-controlled" : "off";
}

// ---------------------------------------------------------------------------------------------------------------- the core
struct Core {
  bool controllerRead = false, codecRead = false;
  uint32_t hwVersion = 0, ctrlInit = 0, ctrlStatus = 0, qtblInfo = 0, qtblAddr = 0, sciaArg3 = 0, sfrAddr = 0, ucAddr = 0, ucSize = 0;
  uint32_t h2xIntEn = 0, bridgeReset = 0, x2rpmh = 0;
  uint32_t intrStatus = 0, intrMask = 0, dbgLpiCtl = 0, dbgLpiStatus = 0, cpuNocLpiCtl = 0, cpuNocLpiStatus = 0, spare0 = 0;
  uint32_t powerStatus = 0, clockConfig = 0;
  uint32_t tzCpuStatus = 0, tzAxiClock = 0, tzFifoReset = 0;
  uint32_t aonLpiCtl = 0, aonLpiStatus = 0, aonSwReset = 0, aonClkCtl = 0, aonSpare = 0, aonVideoLpiCtl = 0, aonVideoLpiStatus = 0;
  uint32_t idle[kVppPipes] = {};
};
// The registers the survey loads from the core, each once: offsets from kIris. Never kCpuCsA2hSoftIntClr or kCpuIcSoftInt.
template <class Load>
Core surveyCore(const Clocks &c, Load load, unsigned *loads)
{
  Core r;
  if (!c.controller) return r;
  struct {
    uint32_t off;
    uint32_t *to;
  } const words[] = {
      {kWrapperHwVersion, &r.hwVersion}, {kCtrlInit, &r.ctrlInit},           {kCtrlStatus, &r.ctrlStatus},
      {kQtblInfo, &r.qtblInfo},          {kQtblAddr, &r.qtblAddr},           {kSciaCmdArg3, &r.sciaArg3},
      {kSfrAddr, &r.sfrAddr},            {kUcRegionAddr, &r.ucAddr},         {kUcRegionSize, &r.ucSize},
      {kH2xSoftIntEn, &r.h2xIntEn},      {kAhbBridgeSyncReset, &r.bridgeReset}, {kX2Rpmh, &r.x2rpmh},
      {kWrapperIntrStatus, &r.intrStatus}, {kWrapperIntrMask, &r.intrMask},  {kDebugBridgeLpiCtl, &r.dbgLpiCtl},
      {kDebugBridgeLpiStatus, &r.dbgLpiStatus}, {kCpuNocLpiCtl, &r.cpuNocLpiCtl}, {kCpuNocLpiStatus, &r.cpuNocLpiStatus},
      {kWrapperSpare0, &r.spare0},       {kCorePowerStatus, &r.powerStatus}, {kCoreClockConfig, &r.clockConfig},
      {kTzCpuStatus, &r.tzCpuStatus},    {kTzAxiClockConfig, &r.tzAxiClock}, {kTzQns4pdxFifoReset, &r.tzFifoReset},
      {kAonNocLpiCtl, &r.aonLpiCtl},     {kAonNocLpiStatus, &r.aonLpiStatus}, {kAonNocCoreSwReset, &r.aonSwReset},
      {kAonNocCoreClkCtl, &r.aonClkCtl}, {kAonSpare, &r.aonSpare},           {kAonVideoCtlNocLpiCtl, &r.aonVideoLpiCtl},
      {kAonVideoCtlNocLpiStatus, &r.aonVideoLpiStatus},
  };
  for (const auto &w : words) *w.to = load(kIris + w.off);
  *loads += sizeof words / sizeof words[0];
  r.controllerRead = true;
  if (c.codec) {
    for (unsigned i = 0; i < kVppPipes; ++i) r.idle[i] = load(kIris + kVcodecIdleStatus + 4 * i);
    *loads += kVppPipes;
    r.codecRead = true;
  }
  return r;
}

// What the readings say about the core and its firmware.
enum class CoreState : uint8_t {
  unknown,         // VIDEO_CC not read
  cold,            // the controller GDSC is collapsed (or GCC's video AHB is off)
  unclocked,       // the controller GDSC is on but its clocks are not
  noFirmware,      // powered, CTRL_STATUS 0 and no queue table: no firmware has started its HFI
  firmwareBooted,  // CTRL_STATUS init bit set, no error: a firmware runs (someone before XNU loaded it)
  firmwareError,   // CTRL_STATUS reports an error code
  otherState,      // powered, something written but not a booted firmware
};
inline unsigned ctrlError(uint32_t status) { return (status >> 1) & 0x7fu; }
inline CoreState coreState(const Clocks &c, const Core &r)
{
  if (!c.ccRead) return branchOn(c.gccAhb) ? CoreState::unknown : CoreState::cold;
  if (!gdscOn(c.mvs0cGdsc)) return CoreState::cold;
  if (!r.controllerRead) return CoreState::unclocked;
  if (ctrlError(r.ctrlStatus)) return CoreState::firmwareError;
  if (r.ctrlStatus & 1u) return CoreState::firmwareBooted;
  if (!r.ctrlStatus && !r.qtblInfo && !r.qtblAddr && !r.ucAddr) return CoreState::noFirmware;
  return CoreState::otherState;
}
inline const char *coreStateName(CoreState s)
{
  switch (s) {
  case CoreState::unknown: return "unknown";
  case CoreState::cold: return "cold";
  case CoreState::unclocked: return "unclocked";
  case CoreState::noFirmware: return "powered-no-firmware";
  case CoreState::firmwareBooted: return "firmware-running";
  case CoreState::firmwareError: return "firmware-error";
  case CoreState::otherState: return "powered-other";
  }
  return "?";
}
inline const char *coreVerdict(CoreState s)
{
  switch (s) {
  case CoreState::unknown: return "the core's power state is unknown (VIDEO_CC not read)";
  case CoreState::cold:
    return "the video core is off (GDSC collapsed or its AHB gated): level 2 powers it from cold, as Linux's iris_vpu_power_on does";
  case CoreState::unclocked: return "the controller domain is on but unclocked: someone left it half on (record and report)";
  case CoreState::noFirmware: return "the core is powered with no firmware: level 3's PAS load starts from here";
  case CoreState::firmwareBooted:
    return "a firmware already runs its HFI (unexpected before XNU): level 3 must shut it down (PAS shutdown 9) before loading";
  case CoreState::firmwareError: return "the firmware reports an error in CTRL_STATUS: record the code";
  case CoreState::otherState: return "the core is powered in a state that is neither cold nor a booted firmware: record it";
  }
  return "";
}

// --------------------------------------------------------------------------------------------------------------- the SMMU
// ARM SMMUv2 (MMU-500): SMR valid 31, mask 30:16, id 14:0; S2CR type 17:16 (0 translate through bank 7:0, 1 bypass, 2 fault);
// CBAR (GR1 +4b) type 17:16; CBA2R (GR1 0x800 +4b) bit 0 VA64; a bank's page: SCTLR +0 (M bit 0), TCR2 +0x10, TTBR0 +0x20,
// TCR +0x30, MAIR0 +0x38, FSR +0x58. IDR0 bit 14 CTTW (coherent table walks), 7:0 groups; IDR1 7:0 banks, 30:28 pages - 1 (log2).
// Read as PianoDpu's survey reads the same SMMU (DpuSurvey.h), for the video streams.
struct SmmuBank {
  uint32_t cbar = 0, cba2r = 0, sctlr = 0, tcr2 = 0, ttbr0lo = 0, ttbr0hi = 0, tcr = 0, mair0 = 0, fsr = 0;
  bool read = false;
};
struct SmmuEntry {
  unsigned group = 0;
  uint32_t smr = 0, s2cr = 0;
  SmmuBank bank;
};
struct SmmuSurvey {
  uint32_t scr0 = 0, idr0 = 0, idr1 = 0, groups = 0, banks = 0, pages = 0;
  const char *error = nullptr;
  SmmuEntry found[6];
  unsigned count = 0, more = 0;
  unsigned freeGroups = 0;      // stream-match groups without the valid bit
  unsigned banksReferenced = 0; // distinct banks a valid group translates through
  unsigned loads = 0;
};
inline bool smrCovers(uint32_t smr, uint16_t sid)
{
  const uint32_t mask = (smr >> 16) & 0x7fffu;
  return ((smr ^ sid) & 0x7fffu & ~mask) == 0;
}
inline bool coherentWalks(const SmmuSurvey &s) { return (s.idr0 >> 14) & 1u; }
template <class Read>
SmmuSurvey surveySmmu(unsigned level, Read rd)   // rd(offset from kSmmu)
{
  SmmuSurvey r;
  auto ld = [&](uint32_t off) {
    ++r.loads;
    return rd(off);
  };
  r.scr0 = ld(0x0);
  r.idr0 = ld(0x20);
  r.idr1 = ld(0x24);
  r.groups = r.idr0 & 0xffu;
  if (r.groups > 128) r.groups = 128;   // Qualcomm: groups above 128 do not behave architecturally
  r.banks = r.idr1 & 0xffu;
  r.pages = 1u << (((r.idr1 >> 28) & 7u) + 1);
  if ((r.idr1 >> 31) || !r.groups || !r.banks || r.banks > 128 || r.pages > 128 || uint64_t(r.pages + r.banks) * 4096 > kSmmuBytes) {
    r.error = "unsupported SMMU geometry (64 KiB pages or out of the 1 MiB window)";
    return r;
  }
  uint32_t used[4] = {0, 0, 0, 0};   // a bit per bank (<= 128)
  for (unsigned i = 0; i < r.groups; ++i) {
    const uint32_t smr = ld(0x800 + 4 * i);
    if (!(smr & 0x80000000u)) {
      ++r.freeGroups;
      continue;
    }
    const uint32_t s2cr = ld(0xc00 + 4 * i);
    const unsigned type = (s2cr >> 16) & 3u, bank = s2cr & 0xffu;
    if (type == 0 && bank < r.banks) used[bank / 32] |= 1u << (bank % 32);
    bool hit = false;
    for (uint32_t sid = kStreamFirst; sid <= kStreamScanLast; ++sid) hit |= smrCovers(smr, uint16_t(sid));
    if (!hit) continue;
    if (r.count >= sizeof r.found / sizeof r.found[0]) {
      ++r.more;
      continue;
    }
    SmmuEntry &e = r.found[r.count++];
    e.group = i;
    e.smr = smr;
    e.s2cr = s2cr;
    if (type != 0 || bank >= r.banks) continue;
    e.bank.cbar = ld(0x1000 + 4 * bank);
    e.bank.cba2r = ld(0x1800 + 4 * bank);
    if (level < 2) continue;
    const uint32_t cb = (r.pages + bank) * 4096;
    e.bank.sctlr = ld(cb + 0x00);
    e.bank.tcr2 = ld(cb + 0x10);
    e.bank.ttbr0lo = ld(cb + 0x20);
    e.bank.ttbr0hi = ld(cb + 0x24);
    e.bank.tcr = ld(cb + 0x30);
    e.bank.mair0 = ld(cb + 0x38);
    e.bank.fsr = ld(cb + 0x58);
    e.bank.read = true;
  }
  for (uint32_t w : used)
    for (; w; w &= w - 1) ++r.banksReferenced;
  return r;
}
inline const char *s2crType(uint32_t s2cr)
{
  const unsigned t = (s2cr >> 16) & 3u;
  return t == 0 ? "translate" : t == 1 ? "bypass" : t == 2 ? "fault" : "reserved";
}
inline const char *cbarType(uint32_t cbar)
{
  const unsigned t = (cbar >> 16) & 3u;
  return t == 0 ? "stage 2 only" : t == 1 ? "stage 1, stage 2 bypass" : t == 2 ? "stage 1, stage 2 fault" : "stage 1 + stage 2";
}
// The entry of one stream, or null.
inline const SmmuEntry *entryFor(const SmmuSurvey &s, uint16_t sid)
{
  for (unsigned i = 0; i < s.count; ++i)
    if (smrCovers(s.found[i].smr, sid)) return &s.found[i];
  return nullptr;
}
// One word per stream for the summary: "none", "bypass", "fault", "bank N off|on|?", "other".
inline const char *streamWord(const SmmuSurvey &s, uint16_t sid)
{
  if (s.error || !s.idr1) return "unread";
  const SmmuEntry *e = entryFor(s, sid);
  if (!e) return "none";
  const unsigned type = (e->s2cr >> 16) & 3u;
  if (type == 1) return "bypass";
  if (type != 0) return "fault";
  if (!e->bank.read) return "bank";
  return (e->bank.sctlr & 1u) ? "bank-on" : "bank-off";
}
inline const char *routeVerdict(const SmmuSurvey &s)
{
  if (s.error || !s.idr1) return "SMMU not read";
  const SmmuEntry *a = entryFor(s, kStreamFirst), *b = entryFor(s, kStreamSecond);
  if (!a && !b)
    return "no stream-match entry for 0x1940/0x1947 (the boot stages never ran the video core): level 4 takes a free group per "
           "stream and a free bank of its own, stage 1 with XNU's tables, IOVAs in [0x80000000, 0xe0000000)";
  if ((a && ((a->s2cr >> 16) & 3u) == 1) || (b && ((b->s2cr >> 16) & 3u) == 1))
    return "a video stream bypasses: managed pages can lie beyond the core's 0xe0000000 device address limit, "
           "so level 4 gives the stream a translating bank";
  return "a video stream already has an entry: someone before XNU set it up; level 4 must decide whether to reuse or replace it "
         "(record the bank, its translation and its owner)";
}

// ------------------------------------------------------------------------------------------------------- the carveout (opt-in)
struct Carveout {
  bool read = false;
  uint32_t words[8] = {};
};
template <class Load>
Carveout surveyCarveout(Load load, unsigned *loads)
{
  Carveout c;
  for (unsigned i = 0; i < 8; ++i) c.words[i] = load(kCarveout + 4 * i);
  *loads += 8;
  c.read = true;
  return c;
}
inline const char *carveoutVerdict(const Carveout &c)
{
  if (!c.read) return "not read (piano-video-carveout=1 reads its first words)";
  if (c.words[0] == 0x464c457fu) return "an ELF header: an image is left there from an earlier load";
  bool zero = true, ones = true;
  for (uint32_t w : c.words) {
    zero &= w == 0;
    ones &= w == 0xffffffffu;
  }
  return zero ? "zeros (readable from EL1; nothing loaded)" : ones ? "all ones (unbacked or blocked?)" : "other data (readable)";
}

}  // namespace pianovideo
