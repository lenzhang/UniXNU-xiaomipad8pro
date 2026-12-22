// SPDX-License-Identifier: GPL-2.0-or-later
// D6 timings for a future IOAV/WindowServer publisher. No allocation or I/O.
#pragma once
#include "DpFake.h"
#include "DpLinkTrain.h"
#include "../include/PianoDpTiming.h"

namespace pianodp {

enum class DpPixelFormat : uint8_t { Rgb8, Rgb10, Ycbcr420 };

struct DpExternalModes {
  static constexpr size_t kMaxModes = kMaxExternalTimingModes;
  size_t count = 0;
  DpExternalTiming modes[kMaxModes]{};
  uint32_t timingIds[kMaxModes]{};
  // The EDID's true native format: preferred detailed timing when present, else the first native CTA SVD; active size
  // (0 when the EDID names none). nativeIndex is its position in modes[] when admitted.
  uint16_t nativeWidth = 0, nativeHeight = 0;
  uint32_t nativeIndex = 0;

  constexpr uint32_t timingId(size_t index) const { return index < count ? timingIds[index] : 0; }
};

constexpr uint32_t kDpExternalMaxPixelKhz = 594000;  // CTA UHD at 60 Hz
// Nominal 30/60 Hz standard timings: 29.97/59.94 (NTSC 1000/1001) and EDID clock rounding (e.g. 60.0002 Hz) fit within
// +-0.5 Hz; anything further outside is refused.
constexpr uint32_t kDpRefreshToleranceMilliHz = 500;

// The exact filter that refused a parsed EDID timing in buildDpExternalModes (None: admitted).
enum class DpModeRefusal : uint8_t {
  None, Format, InvalidLink, LinkRateCap, ModeCount, Tile, NotRgb, Raster, PixelKhzCap, StreamFits,
  RefreshLow, RefreshHigh, Duplicate, TableFull, NoTrainedLink,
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
    case DpModeRefusal::Raster: return "!validFakeRaster(hActive, vActive)";
    case DpModeRefusal::PixelKhzCap: return "pixelKhz > kDpExternalMaxPixelKhz";
    case DpModeRefusal::StreamFits: return dpStreamRefusalName(stream);
    case DpModeRefusal::RefreshLow: return "pixelHz < framePixels*30 (refresh < 30 Hz)";
    case DpModeRefusal::RefreshHigh: return "pixelHz > framePixels*60 (refresh > 60 Hz)";
    case DpModeRefusal::Duplicate: return "duplicate of an earlier admitted timing";
    case DpModeRefusal::TableFull: return "mode table full (kMaxModes = 16), not evaluated";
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

// verdict, when given, receives one entry per parsed EDID mode (indexed like edid.modes).
inline DpExternalModes buildDpExternalModes(const EdidInfo &edid, DpLink link, DpPixelFormat format,
                                            uint32_t sourceMaxRateKhz = kPianoDpMaxRateKhz,
                                            DpModeVerdict *verdict = nullptr)
{
  DpExternalModes table;
  const auto allModes = [&](DpModeRefusal refusal, DpStreamRefusal stream = DpStreamRefusal::None) {
    if (!verdict) return;
    for (size_t i = 0; i < EdidInfo::kMaxModes; ++i) {
      verdict[i].evaluated = true;
      verdict[i].refusal = refusal;
      verdict[i].stream = stream;
    }
  };
  if (format != DpPixelFormat::Rgb8) { allModes(DpModeRefusal::Format); return table; }
  if (!validDpLink(link)) { allModes(DpModeRefusal::InvalidLink); return table; }
  if (link.rateKhz > sourceMaxRateKhz) { allModes(DpModeRefusal::LinkRateCap); return table; }
  if (edid.modeCount > EdidInfo::kMaxModes) { allModes(DpModeRefusal::ModeCount); return table; }
  if (edid.tile.multiTile()) { allModes(DpModeRefusal::Tile); return table; }

  size_t nativeSource = EdidInfo::kNoMode;
  if (edid.preferredMode < edid.modeCount) nativeSource = edid.preferredMode;
  else {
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
    DpMsaTu stream;
    if (!mode.rgb) v.refusal = DpModeRefusal::NotRgb;
    else if (!validFakeRaster(t.hActive, t.vActive)) v.refusal = DpModeRefusal::Raster;
    else if (t.pixelKhz > kDpExternalMaxPixelKhz) v.refusal = DpModeRefusal::PixelKhzCap;
    else {
      const DpStreamRefusal r = dpStreamFitsRefusal(t, link);
      if (r != DpStreamRefusal::None) {
        v.refusal = DpModeRefusal::StreamFits;
        v.stream = r;
      } else if (!computeDpMsaTu(t, link, stream)) {
        v.refusal = DpModeRefusal::StreamFits;
        v.stream = DpStreamRefusal::InvalidTiming;
      }
    }
    if (v.refusal == DpModeRefusal::None) {
      const uint32_t pixelHz = t.pixelKhz * 1000;
      const uint32_t framePixels = uint32_t(stream.hTotal) * stream.vTotal;
      if (pixelHz < uint64_t(framePixels) * kFakeMinRefreshHz) v.refusal = DpModeRefusal::RefreshLow;
      else if (pixelHz > uint64_t(framePixels) * kFakeMaxRefreshHz) v.refusal = DpModeRefusal::RefreshHigh;
      else {
        const uint32_t refresh = uint32_t(((uint64_t(pixelHz) << 16) + framePixels / 2) / framePixels);
        v.timing = {
          {stream.hTotal, t.hActive, t.hSyncWidth, uint16_t(stream.hStart - t.hSyncWidth), t.hSyncOffset, t.hSyncPositive},
          {stream.vTotal, t.vActive, t.vSyncWidth, uint16_t(stream.vStart - t.vSyncWidth), t.vSyncOffset, t.vSyncPositive},
          pixelHz, refresh,
        };
        size_t index = 0;
        while (index < table.count && table.modes[index] != v.timing) ++index;
        if (index != table.count) v.refusal = DpModeRefusal::Duplicate;
        else v.admitted = true;
      }
    }
    if (verdict && i < EdidInfo::kMaxModes) verdict[i] = v;
    if (!v.admitted) continue;
    if (i == nativeSource) table.nativeIndex = uint32_t(table.count);
    table.timingIds[table.count] = dpEdidTimingId(edid, t);
    table.modes[table.count++] = v.timing;
    if (table.count == DpExternalModes::kMaxModes) return table;
  }
  return table;
}

} // namespace pianodp
