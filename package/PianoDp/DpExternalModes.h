// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted portions (what a display is offered: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/soc/dp/DpExternalModes.h, and commits 8c5a3517, b564a441, eb17a7c0, 94d3ce3d)
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The timings a display is offered with. No allocation or I/O.
#pragma once
#include "DpLinkTrain.h"
#include "gpl-2.0-only/DpDsc.h"
#include "../include/PianoDpuOutput.h"

namespace pianodp {

enum class DpPixelFormat : uint8_t { Rgb8, Rgb10, Ycbcr420 };

struct DpExternalModes {
  static constexpr size_t kMaxModes = kMaxExternalTimingModes;
  size_t count = 0;
  size_t preferred = 0;   // the display's own default among the uncompressed modes
  DpExternalTiming modes[kMaxModes]{};
  uint32_t timingIds[kMaxModes]{};
  // The EDID's true native format: preferred detailed timing when present, else the first native CTA SVD; active size
  // (0 when the EDID names none). nativeIndex is its position in modes[] when admitted.
  uint16_t nativeWidth = 0, nativeHeight = 0;
  uint32_t nativeIndex = 0;

  constexpr void clear()
  {
    count = preferred = 0;
    for (auto &m : modes) m = {};
    for (uint32_t &id : timingIds) id = 0;
    nativeWidth = nativeHeight = 0;
    nativeIndex = 0;
  }
  constexpr uint32_t timingId(size_t index) const { return index < count ? timingIds[index] : 0; }
};

constexpr uint32_t kDpMaxPixelKhz = 675000;   // dp_display.h DP_MAX_PIXEL_CLK_KHZ, two pixels per INTF clock

// The exact filter that refused a parsed EDID timing in buildDpExternalModes (None: admitted).
enum class DpModeRefusal : uint8_t {
  None, Format, InvalidLink, LinkRateCap, ModeCount, Tile, NotRgb, PixelKhzCap, StreamFits,
  Refresh, Mixers, Duplicate, TableFull, NoTrainedLink,
};

struct DpModeVerdict {
  DpModeRefusal refusal = DpModeRefusal::None;
  DpStreamRefusal stream = DpStreamRefusal::None;
  bool admitted = false, evaluated = false;
  DpExternalTiming timing{};
};

constexpr const char *dpModeRefusalName(DpModeRefusal refusal, DpStreamRefusal stream = DpStreamRefusal::None)
{
  switch (refusal) {
    case DpModeRefusal::None: return "admitted";
    case DpModeRefusal::Format: return "format != Rgb8";
    case DpModeRefusal::InvalidLink: return "!validDpLink(link)";
    case DpModeRefusal::LinkRateCap: return "link.rateKhz > sourceMaxRateKhz";
    case DpModeRefusal::ModeCount: return "edid.modeCount > kMaxModes";
    case DpModeRefusal::Tile: return "edid.tile.multiTile()";
    case DpModeRefusal::NotRgb: return "!mode.rgb";
    case DpModeRefusal::PixelKhzCap: return "pixelKhz / 2 > kDpMaxPixelKhz";
    case DpModeRefusal::StreamFits: return dpStreamRefusalName(stream);
    case DpModeRefusal::Refresh: return "refresh not representable in 16.16";
    case DpModeRefusal::Mixers: return "more than two mixers carry";
    case DpModeRefusal::Duplicate: return "duplicate of an earlier admitted timing";
    case DpModeRefusal::TableFull: return "mode table full (kMaxModes = 32), not evaluated";
    case DpModeRefusal::NoTrainedLink: return "no trained link";
  }
  return "?";
}

// The complete EDID timing determines the ID. Resolve hash collisions against
// the unfiltered EDID in timing order, so link fallback and preference cannot rename a mode.
struct DpTimingIdentity {
  uint32_t words[6];

  constexpr bool operator<(const DpTimingIdentity &other) const
  {
    for (unsigned i = 0; i < sizeof words / sizeof words[0]; ++i)
      if (words[i] != other.words[i]) return words[i] < other.words[i];
    return false;
  }

  constexpr uint32_t id() const
  {
    uint32_t hash = 2166136261u;
    for (uint32_t word : words) hash = (hash ^ word) * 16777619u;
    // Leave the boot placeholder and collision IDs outside the hash range.
    return 0x40000000u | (hash & 0x1fffffffu);
  }
};

constexpr DpTimingIdentity dpTimingIdentity(const DpTiming &t)
{
  return {{t.pixelKhz,
           uint32_t(t.hActive) << 16 | t.hBlank, uint32_t(t.hSyncOffset) << 16 | t.hSyncWidth,
           uint32_t(t.vActive) << 16 | t.vBlank, uint32_t(t.vSyncOffset) << 16 | t.vSyncWidth,
           unsigned(t.hSyncPositive) | unsigned(t.vSyncPositive) << 1 |
           unsigned(t.separateSync) << 2 | unsigned(t.interlaced) << 3}};
}

inline uint32_t dpEdidTimingId(const EdidInfo &edid, const DpTiming &timing)
{
  const auto key = dpTimingIdentity(timing);
  const uint32_t id = key.id();
  bool collision = false;
  uint32_t earlier = 0;
  for (size_t i = 0; i < edid.modeCount; ++i) {
    const auto other = dpTimingIdentity(edid.modes[i].timing);
    if (other < key) {
      ++earlier;
      collision |= other.id() == id;
    }
  }
  return collision ? 0x60000000u + earlier : id;
}

// Desktop policy: no larger than the display, at least 50 Hz, then area and refresh. Keep the first descriptor on an exact tie.
constexpr bool dpPreferTiming(const DpExternalTiming &a, bool aPreferred, const DpExternalTiming &b, bool bPreferred, uint32_t native)
{
  auto smooth = [](const DpExternalTiming &t) { return t.refresh16_16 >= (50u << 16); };
  auto area = [](const DpExternalTiming &t) { return uint32_t(t.horizontal.active) * t.vertical.active; };
  if ((area(a) > native) != (area(b) > native)) return area(b) > native;
  if (smooth(a) != smooth(b)) return smooth(a);
  if (area(a) != area(b)) return area(a) > area(b);
  if (a.refresh16_16 != b.refresh16_16) return a.refresh16_16 > b.refresh16_16;
  return aPreferred && !bPreferred;
}

// Whether a mode goes over the link and through the DPU, compressed or as it is.
constexpr bool dpCarried(const EdidMode &mode, DpLink link, bool dsc, DpExternalTiming &timing)
{
  const DpTiming &t = mode.timing;
  if (!mode.rgb || !dpStreamFits(t, link, dsc) || t.pixelKhz / 2 > kDpMaxPixelKhz) return false;
  const uint16_t hTotal = uint16_t(t.hActive + t.hBlank), vTotal = uint16_t(t.vActive + t.vBlank);
  const uint32_t pixelHz = t.pixelKhz * 1000, framePixels = uint32_t(hTotal) * vTotal;
  const uint64_t refresh = ((uint64_t(pixelHz) << 16) + framePixels / 2) / framePixels;
  if (refresh > UINT32_MAX) return false;  // not representable in 16.16
  timing = {
    {hTotal, t.hActive, t.hSyncWidth, uint16_t(t.hBlank - t.hSyncOffset - t.hSyncWidth), t.hSyncOffset, t.hSyncPositive},
    {vTotal, t.vActive, t.vSyncWidth, uint16_t(t.vBlank - t.vSyncOffset - t.vSyncWidth), t.vSyncOffset, t.vSyncPositive},
    pixelHz, uint32_t(refresh), dsc,
  };
  return pianodpu::external::mixers(pianodpu::external::timing(timing), dsc);
}

// Whether only compression brings a mode within the link. 4K at 120 Hz with a long blanking (1360.8 MHz on some displays) is beyond
// kDpMaxPixelKhz: CTA-861's timing of the same picture is not.
constexpr bool dpNeedsDsc(EdidMode mode, DpLink link, DpExternalTiming &timing)
{
  constexpr DpTiming uhd120 = edid_detail::vicTiming(118);
  DpTiming &t = mode.timing;
  const uint64_t frame = uint64_t(t.hActive + t.hBlank) * (t.vActive + t.vBlank);
  if (t.hActive == uhd120.hActive && t.vActive == uhd120.vActive && t.pixelKhz > uhd120.pixelKhz && !t.interlaced &&
      (t.pixelKhz * uint64_t(1000) + frame / 2) / frame == 120) t = uhd120;
  return !dpStreamFits(t, link) && dpCarried(mode, link, true, timing);
}

// verdict, when given, receives one entry per parsed EDID mode (indexed like edid.modes).
inline void buildDpExternalModes(const EdidInfo &edid, DpLink link, DpPixelFormat format, DpExternalModes &table,
                                 uint32_t sourceMaxRateKhz = kPianoDpMaxRateKhz, DpModeVerdict *verdict = nullptr)
{
  table.clear();
  const auto allModes = [&](DpModeRefusal refusal, DpStreamRefusal stream = DpStreamRefusal::None) {
    if (!verdict) return;
    for (size_t i = 0; i < EdidInfo::kMaxModes; ++i) {
      verdict[i].evaluated = true;
      verdict[i].refusal = refusal;
      verdict[i].stream = stream;
    }
  };
  if (format != DpPixelFormat::Rgb8) { allModes(DpModeRefusal::Format); return; }
  if (!validDpLink(link)) { allModes(DpModeRefusal::InvalidLink); return; }
  if (link.rateKhz > sourceMaxRateKhz) { allModes(DpModeRefusal::LinkRateCap); return; }
  if (edid.modeCount > EdidInfo::kMaxModes) { allModes(DpModeRefusal::ModeCount); return; }
  if (edid.tile.multiTile()) { allModes(DpModeRefusal::Tile); return; }

  // The largest detailed timing is the display's own size (e.g. 5K in DisplayID when Base DTD[0] is a 4K/QHD compatibility
  // timing); a larger CTA VIC is scaled down and is not the default.
  uint32_t nativeArea = 0;
  for (size_t i = 0; i < edid.modeCount; ++i) {
    const DpTiming &t = edid.modes[i].timing;
    const uint32_t area = uint32_t(t.hActive) * t.vActive;
    if (!edid.modes[i].vic && area > nativeArea) nativeArea = area;
  }
  size_t nativeSource = EdidInfo::kNoMode;
  if (nativeArea) {
    if (edid.preferredMode < edid.modeCount && !edid.modes[edid.preferredMode].vic &&
        uint32_t(edid.modes[edid.preferredMode].timing.hActive) * edid.modes[edid.preferredMode].timing.vActive == nativeArea) {
      nativeSource = edid.preferredMode;
    } else {
      for (size_t i = 0; i < edid.modeCount; ++i) {
        if (edid.modes[i].vic) continue;
        const uint32_t area = uint32_t(edid.modes[i].timing.hActive) * edid.modes[i].timing.vActive;
        if (area != nativeArea) continue;
        if (nativeSource == EdidInfo::kNoMode || (edid.modes[i].preferred && !edid.modes[nativeSource].preferred))
          nativeSource = i;
      }
    }
  } else {
    for (size_t i = 0; i < edid.modeCount; ++i)
      if (edid.modes[i].vic && edid.nativeVic(edid.modes[i].vic)) {
        nativeSource = i;
        break;
      }
  }
  if (nativeSource != EdidInfo::kNoMode) {
    table.nativeWidth = edid.modes[nativeSource].timing.hActive;
    table.nativeHeight = edid.modes[nativeSource].timing.vActive;
  }

  // Order: the EDID preferred detailed timing first; then the other timings by descending pixel clock (best video
  // timing the link carries), higher refresh at equal clock, detailed timings before VICs, then EDID / advertisement order.
  bool used[EdidInfo::kMaxModes]{};
  bool preferredMarked = false, nativeAdmitted = false;
  for (size_t pass = 0; pass < edid.modeCount; ++pass) {
    size_t i = EdidInfo::kNoMode;
    if (edid.preferredMode < edid.modeCount && !used[edid.preferredMode]) i = edid.preferredMode;
    else {
      for (size_t k = 0; k < edid.modeCount; ++k) {
        if (used[k]) continue;
        if (i == EdidInfo::kNoMode) {
          i = k;
          continue;
        }
        const DpTiming &a = edid.modes[k].timing, &b = edid.modes[i].timing;
        if (a.pixelKhz != b.pixelKhz) {
          if (a.pixelKhz > b.pixelKhz) i = k;
        } else {
          const uint64_t aPixels = uint64_t(a.hActive + a.hBlank) * (a.vActive + a.vBlank);
          const uint64_t bPixels = uint64_t(b.hActive + b.hBlank) * (b.vActive + b.vBlank);
          if (aPixels != bPixels) {
            if (aPixels < bPixels) i = k; // same pixel clock: higher refresh first
          } else if ((edid.modes[k].vic != 0) != (edid.modes[i].vic != 0)) {
            if (edid.modes[k].vic == 0) i = k;
          }
        }
      }
    }
    used[i] = true;
    const EdidMode &mode = edid.modes[i];
    const DpTiming &t = mode.timing;
    DpModeVerdict v;
    v.evaluated = true;
    const DpStreamRefusal r = dpStreamFitsRefusal(t, link);
    if (!mode.rgb) v.refusal = DpModeRefusal::NotRgb;
    else if (r != DpStreamRefusal::None) {
      v.refusal = DpModeRefusal::StreamFits;
      v.stream = r;
    } else if (t.pixelKhz / 2 > kDpMaxPixelKhz) v.refusal = DpModeRefusal::PixelKhzCap;
    else {
      const uint16_t hTotal = uint16_t(t.hActive + t.hBlank), vTotal = uint16_t(t.vActive + t.vBlank);
      const uint32_t pixelHz = t.pixelKhz * 1000, framePixels = uint32_t(hTotal) * vTotal;
      const uint64_t refresh = ((uint64_t(pixelHz) << 16) + framePixels / 2) / framePixels;
      v.timing = {
        {hTotal, t.hActive, t.hSyncWidth, uint16_t(t.hBlank - t.hSyncOffset - t.hSyncWidth), t.hSyncOffset, t.hSyncPositive},
        {vTotal, t.vActive, t.vSyncWidth, uint16_t(t.vBlank - t.vSyncOffset - t.vSyncWidth), t.vSyncOffset, t.vSyncPositive},
        pixelHz, uint32_t(refresh), false,
      };
      size_t index = 0;
      while (index < table.count && table.modes[index] != v.timing) ++index;
      if (refresh > UINT32_MAX) v.refusal = DpModeRefusal::Refresh;
      else if (!pianodpu::external::mixers(pianodpu::external::timing(v.timing))) v.refusal = DpModeRefusal::Mixers;
      else if (index != table.count) v.refusal = DpModeRefusal::Duplicate;
      else v.admitted = true;
    }
    if (verdict && i < EdidInfo::kMaxModes) verdict[i] = v;
    if (!v.admitted) continue;
    if (i == nativeSource) {
      table.nativeIndex = uint32_t(table.count);
      nativeAdmitted = true;
    }
    if (table.count == 0) {
      table.preferred = 0;
      preferredMarked = mode.preferred;
    } else if (dpPreferTiming(v.timing, mode.preferred, table.modes[table.preferred], preferredMarked, nativeArea)) {
      table.preferred = table.count;
      preferredMarked = mode.preferred;
    }
    table.timingIds[table.count] = dpEdidTimingId(edid, t);
    table.modes[table.count++] = v.timing;
    if (table.count == DpExternalModes::kMaxModes) break;
  }
  // The policy's default comes first in the offered list; the other uncompressed modes keep their order.
  if (table.count && table.preferred) {
    const size_t from = table.preferred;
    const DpExternalTiming timing = table.modes[from];
    const uint32_t id = table.timingIds[from];
    for (size_t k = from; k; --k) {
      table.modes[k] = table.modes[k - 1];
      table.timingIds[k] = table.timingIds[k - 1];
    }
    table.modes[0] = timing;
    table.timingIds[0] = id;
    if (nativeAdmitted) {
      if (table.nativeIndex == from) table.nativeIndex = 0;
      else if (table.nativeIndex < from) ++table.nativeIndex;
    }
    table.preferred = 0;
  }
  if (!nativeAdmitted && table.nativeWidth && table.nativeHeight) {
    for (size_t k = 0; k < table.count; ++k)
      if (table.modes[k].horizontal.active == table.nativeWidth && table.modes[k].vertical.active == table.nativeHeight) {
        table.nativeIndex = uint32_t(k);
        break;
      }
  }
}

inline DpExternalModes buildDpExternalModes(const EdidInfo &edid, DpLink link, DpPixelFormat format,
                                            uint32_t sourceMaxRateKhz = kPianoDpMaxRateKhz,
                                            DpModeVerdict *verdict = nullptr)
{
  DpExternalModes table;
  buildDpExternalModes(edid, link, format, table, sourceMaxRateKhz, verdict);
  return table;
}

// The modes only compression brings within the link, sorted by descending pixel area then descending refresh rate after the
// uncompressed ones. When uncompressed modes do not reach the EDID's native resolution (e.g. a 2-lane dock carrying 2560x1440
// uncompressed on a 4K/5K DSC monitor, or 0 uncompressed modes), promote the best native DSC mode (>= 50 Hz, preferring
// 50..65 Hz and EDID preferred within that band for reliable initial training, else highest refresh >= 50 Hz) to modes[0].
inline void addCompressedModes(DpExternalModes &table, const EdidInfo &edid, DpLink link, const sm8750dp::DpDscSinkCaps &sink)
{
  if (!validDpLink(link) || edid.modeCount > EdidInfo::kMaxModes || edid.tile.multiTile()) return;
  const size_t before = table.count;
  uint8_t candIdx[EdidInfo::kMaxModes]{};
  uint32_t candRefresh[EdidInfo::kMaxModes]{};
  size_t candCount = 0;
  for (unsigned source = 0; source < 2; ++source) {
    for (size_t i = 0; i < edid.modeCount; ++i) {
      const EdidMode &mode = edid.modes[i];
      DpExternalTiming timing;
      if (unsigned(mode.vic != 0) != source || !dpNeedsDsc(mode, link, timing) ||
          !sm8750dp::dpDscConfig(timing.horizontal.active, timing.vertical.active, timing.pixelHz / 1000, sink).slices) continue;
      bool dup = false;
      for (size_t k = 0; k < before && !dup; ++k) dup = table.modes[k] == timing;
      DpExternalTiming prev;
      for (size_t k = 0; k < candCount && !dup; ++k)
        dup = dpNeedsDsc(edid.modes[candIdx[k]], link, prev) && prev == timing;
      if (!dup && candCount < EdidInfo::kMaxModes) {
        candIdx[candCount] = uint8_t(i);
        candRefresh[candCount] = timing.refresh16_16;
        ++candCount;
      }
    }
  }
  const auto areaOf = [](const DpExternalTiming &t) { return uint64_t(t.horizontal.active) * t.vertical.active; };
  for (size_t i = 1; i < candCount; ++i) {
    const uint8_t idx = candIdx[i];
    const uint32_t ref = candRefresh[i];
    const DpTiming &item = edid.modes[idx].timing;
    const uint64_t itemArea = uint64_t(item.hActive) * item.vActive;
    size_t j = i;
    while (j > 0) {
      const DpTiming &prev = edid.modes[candIdx[j - 1]].timing;
      const uint64_t prevArea = uint64_t(prev.hActive) * prev.vActive;
      const bool ahead = itemArea != prevArea ? itemArea > prevArea
                       : ref != candRefresh[j - 1] ? ref > candRefresh[j - 1]
                       : item.pixelKhz > prev.pixelKhz;
      if (!ahead) break;
      candIdx[j] = candIdx[j - 1];
      candRefresh[j] = candRefresh[j - 1];
      --j;
    }
    candIdx[j] = idx;
    candRefresh[j] = ref;
  }
  bool candPreferred[DpExternalModes::kMaxModes]{};
  for (size_t i = 0; i < candCount && table.count < DpExternalModes::kMaxModes; ++i) {
    const size_t idx = candIdx[i];
    DpExternalTiming timing;
    if (!dpNeedsDsc(edid.modes[idx], link, timing)) continue;
    candPreferred[table.count] = edid.modes[idx].preferred || idx == edid.preferredMode;
    table.timingIds[table.count] = dpEdidTimingId(edid, edid.modes[idx].timing);
    table.modes[table.count++] = timing;
  }
  if (table.count > before && table.nativeWidth && table.nativeHeight) {
    const uint64_t nativeArea = uint64_t(table.nativeWidth) * table.nativeHeight;
    const uint64_t defaultArea = before ? areaOf(table.modes[0]) : 0;
    if (defaultArea < nativeArea) {
      const auto isSmooth = [](const DpExternalTiming &t) { return t.refresh16_16 >= (50u << 16); };
      const auto inInitialBand = [](const DpExternalTiming &t) {
        return t.refresh16_16 >= (50u << 16) && t.refresh16_16 <= (65u << 16);
      };
      size_t bestIdx = table.count;
      for (size_t i = before; i < table.count; ++i) {
        const DpExternalTiming &cand = table.modes[i];
        if (areaOf(cand) != nativeArea || !isSmooth(cand)) continue;
        if (bestIdx == table.count) {
          bestIdx = i;
          continue;
        }
        const DpExternalTiming &cur = table.modes[bestIdx];
        const bool candBand = inInitialBand(cand), curBand = inInitialBand(cur);
        const bool candPref = candPreferred[i], curPref = candPreferred[bestIdx];
        if (candBand != curBand) {
          if (candBand) bestIdx = i;
        } else if (candBand && candPref != curPref) {
          if (candPref) bestIdx = i;
        } else if (cand.refresh16_16 > cur.refresh16_16) {
          bestIdx = i;
        }
      }
      if (bestIdx < table.count) {
        const DpExternalTiming timing = table.modes[bestIdx];
        const uint32_t id = table.timingIds[bestIdx];
        for (size_t k = bestIdx; k; --k) {
          table.modes[k] = table.modes[k - 1];
          table.timingIds[k] = table.timingIds[k - 1];
        }
        table.modes[0] = timing;
        table.timingIds[0] = id;
        table.preferred = 0;
        table.nativeIndex = 0;
      }
    }
  }
}

// When a 4K display offers no 3840x2160 mode fitting the link (for example a monitor without VIC 95), append CTA-861
// 3840x2160@30 (VIC 95, 297 MHz) if the link and DPU carry it.
inline void addFallback4k30Mode(DpExternalModes &table, const EdidInfo &edid, DpLink link)
{
  if (table.nativeWidth != 3840 || table.nativeHeight != 2160 || table.count >= DpExternalModes::kMaxModes) return;
  for (size_t i = 0; i < table.count; ++i)
    if (table.modes[i].horizontal.active == 3840 && table.modes[i].vertical.active == 2160) return;
  const DpTiming t = edid_detail::vicTiming(95);
  if (!t.pixelKhz || dpStreamFitsRefusal(t, link) != DpStreamRefusal::None) return;
  const uint16_t hTotal = uint16_t(t.hActive + t.hBlank), vTotal = uint16_t(t.vActive + t.vBlank);
  const uint32_t pixelHz = t.pixelKhz * 1000, framePixels = uint32_t(hTotal) * vTotal;
  const uint64_t refresh = ((uint64_t(pixelHz) << 16) + framePixels / 2) / framePixels;
  if (refresh > UINT32_MAX) return;
  const DpExternalTiming timing{
    {hTotal, t.hActive, t.hSyncWidth, uint16_t(t.hBlank - t.hSyncOffset - t.hSyncWidth), t.hSyncOffset, t.hSyncPositive},
    {vTotal, t.vActive, t.vSyncWidth, uint16_t(t.vBlank - t.vSyncOffset - t.vSyncWidth), t.vSyncOffset, t.vSyncPositive},
    pixelHz, uint32_t(refresh), false,
  };
  if (!pianodpu::external::mixers(pianodpu::external::timing(timing))) return;
  table.timingIds[table.count] = dpEdidTimingId(edid, t);
  table.modes[table.count++] = timing;
}

} // namespace pianodp
