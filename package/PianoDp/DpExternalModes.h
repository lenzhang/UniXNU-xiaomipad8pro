// SPDX-License-Identifier: GPL-2.0-or-later
// D6 timings for a future IOAV/WindowServer publisher. No allocation or I/O.
#pragma once
#include "DpFake.h"
#include "DpLinkTrain.h"
#include "../include/PianoDpTiming.h"

namespace pianodp {

enum class DpPixelFormat : uint8_t { Rgb8, Rgb10, Ycbcr420 };

struct DpExternalModes {
  static constexpr size_t kMaxModes = 16;
  static constexpr uint32_t kFirstTimingId = kFirstExternalTimingId;
  size_t count = 0;
  DpExternalTiming modes[kMaxModes]{};

  constexpr uint32_t timingId(size_t index) const { return index < count ? kFirstTimingId + uint32_t(index) : 0; }
};

constexpr uint32_t kDpExternalMaxPixelKhz = 594000;  // CTA UHD at 60 Hz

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

// Keep detailed timings (including the base preferred timing) before VICs, in EDID
// order within each group. Identical rasters, clocks and syncs share an ID.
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

  for (unsigned source = 0; source < 2; ++source) {
    for (size_t i = 0; i < edid.modeCount; ++i) {
      const EdidMode &mode = edid.modes[i];
      const DpTiming &t = mode.timing;
      if (unsigned(mode.vic != 0) != source) continue;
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
      table.modes[table.count++] = v.timing;
      if (table.count == DpExternalModes::kMaxModes) return table;
    }
  }
  return table;
}

} // namespace pianodp
