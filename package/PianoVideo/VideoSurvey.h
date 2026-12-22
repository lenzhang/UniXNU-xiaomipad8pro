// SPDX-License-Identifier: BSD-2-Clause-Patent
// Iris clock words, load votes and thermal operating-point limits.
#pragma once
#include "VideoHw.h"

namespace pianovideo {

inline bool branchOn(uint32_t cbcr) { return (cbcr & kCbcrEnable) && (!(cbcr & kCbcrOff) || (cbcr & kCbcrHwcg)); }
inline bool gdscOn(uint32_t gdscr) { return (gdscr >> 31) & 1u; }   // GDSCR bit 31: PWR_ON

inline uint64_t pllHz(uint32_t l, uint32_t alpha) { return kXoHz * (l & 0xffffu) + kXoHz * (alpha & 0xffffu) / 65536; }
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

}  // namespace pianovideo
