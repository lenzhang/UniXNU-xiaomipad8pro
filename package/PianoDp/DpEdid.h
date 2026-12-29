// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted portions (DpEdid.h, see UPSTREAM)
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// EDID 1.4, CTA-861 and DisplayID timing model. No allocation or I/O.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "../include/PianoDpDisplay.h"
#include "DpPort.h"

namespace pianodp {

constexpr size_t kEdidBlockBytes = 128, kEdidMaxBlocks = 4;
constexpr size_t kEdidMaxBytes = kEdidBlockBytes * kEdidMaxBlocks;
constexpr uint32_t kDpRbrKhz = kRateRbr * 100, kDpHbrKhz = kRateHbr * 100, kDpHbr2Khz = kRateHbr2 * 100;
constexpr uint32_t kDpHbr3Khz = 810000, kPianoDpMaxRateKhz = kRateMaxMbps * 100;

struct DpLink {
  uint32_t rateKhz = 0;  // link symbol clock, one symbol per ten wire bits per lane
  unsigned lanes = 0;
};

constexpr bool validDpLaneCount(unsigned lanes) { return lanes == 1 || lanes == 2 || lanes == 4; }
constexpr bool validDpLink(DpLink link)
{
  return validDpLaneCount(link.lanes) &&
         (link.rateKhz == kDpRbrKhz || link.rateKhz == kDpHbrKhz ||
          link.rateKhz == kDpHbr2Khz || link.rateKhz == kDpHbr3Khz);
}

struct DpTiming {
  uint32_t pixelKhz = 0;
  uint16_t hActive = 0, hBlank = 0, hSyncOffset = 0, hSyncWidth = 0;
  // For an interlaced DTD these are the on-wire EDID values per field.
  uint16_t vActive = 0, vBlank = 0, vSyncOffset = 0, vSyncWidth = 0;
  bool hSyncPositive = false, vSyncPositive = false;
  bool separateSync = true, interlaced = false;
};

constexpr bool validDpTiming(const DpTiming &timing)
{
  return timing.pixelKhz && timing.hActive && timing.vActive && timing.hBlank && timing.vBlank &&
         timing.hSyncWidth && timing.vSyncWidth &&
         uint32_t(timing.hActive) + timing.hBlank <= UINT16_MAX &&
         uint32_t(timing.vActive) + timing.vBlank <= UINT16_MAX &&
         uint32_t(timing.hSyncOffset) + timing.hSyncWidth <= timing.hBlank &&
         uint32_t(timing.vSyncOffset) + timing.vSyncWidth <= timing.vBlank;
}

constexpr unsigned kDpRgb8BitsPerPixel = 24;

// 8b/10b: a lane carries rate x 8 / 10 of payload. The blanking is in the pixel clock. DSC leaves 8 bits per pixel, and the error
// correction it needs takes 2.4% of the link (msm dp_ctrl.c).
constexpr bool dpCarries(DpLink link, uint32_t pixelKhz, bool dsc = false)
{
  if (!validDpLink(link)) return false;
  const uint64_t kbps = uint64_t(link.lanes) * link.rateKhz * 8;
  return dsc ? uint64_t(pixelKhz) * 8 <= kbps * 976 / 1000 : uint64_t(pixelKhz) * kDpRgb8BitsPerPixel <= kbps;
}

constexpr bool edidModeFits(const DpTiming &timing, DpLink link, bool dsc = false)
{
  return validDpTiming(timing) && dpCarries(link, timing.pixelKhz, dsc);
}

// The first predicate of dpStreamFits that refuses a timing (exact order; logs name it).
enum class DpStreamRefusal : uint8_t {
  None, InvalidTiming, InvalidLink, Bandwidth, Interlaced, SeparateSync, HSyncWidth, VSyncWidth,
};

constexpr DpStreamRefusal dpStreamFitsRefusal(const DpTiming &timing, DpLink link, bool dsc = false)
{
  if (!validDpTiming(timing)) return DpStreamRefusal::InvalidTiming;
  if (!validDpLink(link)) return DpStreamRefusal::InvalidLink;
  if (!dpCarries(link, timing.pixelKhz, dsc)) return DpStreamRefusal::Bandwidth;
  if (timing.interlaced) return DpStreamRefusal::Interlaced;
  if (!timing.separateSync) return DpStreamRefusal::SeparateSync;
  if (timing.hSyncWidth > 0x7fff) return DpStreamRefusal::HSyncWidth;
  if (timing.vSyncWidth > 0x7fff) return DpStreamRefusal::VSyncWidth;
  return DpStreamRefusal::None;
}

constexpr const char *dpStreamRefusalName(DpStreamRefusal refusal, bool dsc = false)
{
  switch (refusal) {
    case DpStreamRefusal::None: return "none";
    case DpStreamRefusal::InvalidTiming: return "!validDpTiming";
    case DpStreamRefusal::InvalidLink: return "!validDpLink(link)";
    case DpStreamRefusal::Bandwidth: return dsc ? "!dpCarries(DSC bandwidth)" : "!modeFits(RGB8 bandwidth)";
    case DpStreamRefusal::Interlaced: return "timing.interlaced";
    case DpStreamRefusal::SeparateSync: return "!timing.separateSync";
    case DpStreamRefusal::HSyncWidth: return "hSyncWidth > 0x7fff";
    case DpStreamRefusal::VSyncWidth: return "vSyncWidth > 0x7fff";
  }
  return "?";
}

constexpr bool dpStreamFits(const DpTiming &timing, DpLink link, bool dsc = false)
{
  return dpStreamFitsRefusal(timing, link, dsc) == DpStreamRefusal::None;
}

struct EdidMode {
  DpTiming timing;
  uint8_t vic = 0; // zero for a detailed timing, otherwise a CTA or CTA-equivalent HDMI VIC
  bool rgb = true;
  bool preferred = false;
};

struct EdidTile {
  uint8_t columns = 0, rows = 0, column = 0, row = 0;
  uint32_t width = 0, height = 0;
  bool singleEnclosure = false;
  uint8_t topologyId[9]{};

  constexpr bool multiTile() const { return columns > 1 || rows > 1; }
};

struct EdidInfo {
  // Modern high-refresh / ultrawide monitors carry Base DTDs, CTA DTDs + SVDs + T7VTDBs, and DisplayID Type I/VII blocks.
  static constexpr size_t kMaxModes = 64;
  static constexpr size_t kNoMode = ~size_t(0);
  size_t preferredMode = kNoMode; // base-block first DTD when the preferred-timing feature bit (byte 24 bit 1) is set
  char manufacturer[4]{};
  uint16_t vendorCode = 0, productCode = 0, year = 0;
  uint32_t serial = 0;
  uint8_t week = 0;
  pianodpd::Sink::Name name;
  uint16_t widthMm = 0, heightMm = 0;  // both zero when the base block gives only an aspect ratio or no size
  uint8_t extensionCount = 0;
  bool digitalInput = false;
  bool basicAudio = false, audioDataBlock = false;
  bool underscan = false, ycbcr444 = false, ycbcr422 = false;
  size_t modeCount = 0;
  EdidMode modes[kMaxModes]{};  // detailed timings in EDID order, then advertised video codes
  uint32_t vicBits[8]{};        // includes advertised SVDs outside the model's timing table
  uint64_t nativeVicBits = 0;   // only VICs 1–64 can carry the SVD native flag
  uint8_t hdmiVicBits = 0;     // HDMI VICs 1–4 from the HDMI VSDB
  EdidTile tile{};

  constexpr void clear()
  {
    preferredMode = kNoMode;
    for (char &c : manufacturer) c = 0;
    vendorCode = productCode = year = 0;
    serial = 0;
    week = 0;
    name = {};
    widthMm = heightMm = 0;
    extensionCount = 0;
    digitalInput = basicAudio = audioDataBlock = underscan = ycbcr444 = ycbcr422 = false;
    modeCount = 0;
    for (auto &m : modes) m = {};
    for (uint32_t &v : vicBits) v = 0;
    nativeVicBits = 0;
    hdmiVicBits = 0;
    tile = {};
  }
  constexpr bool hasAudio() const { return basicAudio || audioDataBlock; }
  constexpr bool hasVic(uint8_t vic) const { return (vicBits[vic / 32] >> (vic % 32)) & 1; }
  constexpr bool nativeVic(uint8_t vic) const
  {
    return vic >= 1 && vic <= 64 && ((nativeVicBits >> (vic - 1)) & 1);
  }
};

enum class EdidStatus : uint8_t {
  Ok, InvalidSize, BadHeader, BadChecksum, UnsupportedVersion, BadTiming, BadExtension,
};

namespace edid_detail {

constexpr size_t kDescriptorBytes = 18;

inline bool allZero(const uint8_t *bytes, size_t length)
{
  for (size_t i = 0; i < length; ++i)
    if (bytes[i]) return false;
  return true;
}

inline uint16_t le16(const uint8_t *bytes) { return uint16_t(bytes[0] | (bytes[1] << 8)); }

inline bool edidChecksumOk(const uint8_t *block)
{
  unsigned sum = 0;
  for (size_t i = 0; i < kEdidBlockBytes; ++i) sum += block[i];
  return (sum & 0xff) == 0;
}

inline bool edidHeaderOk(const uint8_t *block)
{
  constexpr uint8_t header[] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
  for (size_t i = 0; i < sizeof header; ++i)
    if (block[i] != header[i]) return false;
  return true;
}

inline bool isDisplayDescriptor(const uint8_t *descriptor)
{
  const uint8_t tag = descriptor[3];
  return !le16(descriptor) && !descriptor[2] && (tag <= 0x10 || tag >= 0xf7) &&
         (!descriptor[4] || tag == 0xfd);  // EDID 1.4 range limits may use byte 4.
}

inline EdidStatus appendDtd(EdidInfo &info, const uint8_t *dtd)
{
  const bool separateSync = (dtd[17] & 0x18) == 0x18;
  const DpTiming timing{
    uint32_t(le16(dtd)) * 10,
    uint16_t(dtd[2] | ((dtd[4] & 0xf0) << 4)), uint16_t(dtd[3] | ((dtd[4] & 0x0f) << 8)),
    uint16_t(dtd[8] | ((dtd[11] & 0xc0) << 2)), uint16_t(dtd[9] | ((dtd[11] & 0x30) << 4)),
    uint16_t(dtd[5] | ((dtd[7] & 0xf0) << 4)), uint16_t(dtd[6] | ((dtd[7] & 0x0f) << 8)),
    uint16_t((dtd[10] >> 4) | ((dtd[11] & 0x0c) << 2)), uint16_t((dtd[10] & 0x0f) | ((dtd[11] & 3) << 4)),
    separateSync && (dtd[17] & 2), separateSync && (dtd[17] & 4), separateSync, bool(dtd[17] & 0x80),
  };
  if (!validDpTiming(timing)) return EdidStatus::BadTiming;
  if (info.modeCount < EdidInfo::kMaxModes) info.modes[info.modeCount++] = {timing, 0};
  return EdidStatus::Ok;
}

// CTA-861 progressive desktop, TV, ultrawide, UHD and high-refresh timings (Linux drm_edid.c edid_cea_modes_1).
constexpr DpTiming vicTiming(uint8_t vic)
{
  switch (vic) {
    case 1: return {25175, 640, 160, 16, 96, 480, 45, 10, 2, false, false};
    case 4: case 69: return {74250, 1280, 370, 110, 40, 720, 30, 5, 5, true, true};
    case 16: case 76: return {148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
    case 19: case 68: return {74250, 1280, 700, 440, 40, 720, 30, 5, 5, true, true};
    case 31: case 75: return {148500, 1920, 720, 528, 44, 1080, 45, 4, 5, true, true};
    case 32: case 72: return {74250, 1920, 830, 638, 44, 1080, 45, 4, 5, true, true};
    case 33: case 73: return {74250, 1920, 720, 528, 44, 1080, 45, 4, 5, true, true};
    case 34: case 74: return {74250, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
    case 41: case 70: return {148500, 1280, 700, 440, 40, 720, 30, 5, 5, true, true};
    case 47: case 71: return {148500, 1280, 370, 110, 40, 720, 30, 5, 5, true, true};
    case 63: case 78: return {297000, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
    case 64: case 77: return {297000, 1920, 720, 528, 44, 1080, 45, 4, 5, true, true};
    case 86: return {99000, 2560, 1190, 998, 44, 1080, 20, 4, 5, true, true};
    case 87: return {90000, 2560, 640, 448, 44, 1080, 45, 4, 5, true, true};
    case 88: return {118800, 2560, 960, 768, 44, 1080, 45, 4, 5, true, true};
    case 89: return {185625, 2560, 740, 548, 44, 1080, 45, 4, 5, true, true};
    case 90: return {198000, 2560, 440, 248, 44, 1080, 20, 4, 5, true, true};
    case 91: return {371250, 2560, 410, 218, 44, 1080, 170, 4, 5, true, true};
    case 92: return {495000, 2560, 740, 548, 44, 1080, 170, 4, 5, true, true};
    case 93: case 103: return {297000, 3840, 1660, 1276, 88, 2160, 90, 8, 10, true, true};
    case 94: case 104: return {297000, 3840, 1440, 1056, 88, 2160, 90, 8, 10, true, true};
    case 95: case 105: return {297000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};
    case 96: case 106: return {594000, 3840, 1440, 1056, 88, 2160, 90, 8, 10, true, true};
    case 97: case 107: return {594000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};
    case 98: return {297000, 4096, 1404, 1020, 88, 2160, 90, 8, 10, true, true};
    case 99: return {297000, 4096, 1184, 968, 88, 2160, 90, 8, 10, true, true};
    case 100: return {297000, 4096, 304, 88, 88, 2160, 90, 8, 10, true, true};
    case 101: return {594000, 4096, 1184, 968, 88, 2160, 90, 8, 10, true, true};
    case 102: return {594000, 4096, 304, 88, 88, 2160, 90, 8, 10, true, true};
    case 117: case 119: return {1188000, 3840, 1440, 1056, 88, 2160, 90, 8, 10, true, true};
    case 118: case 120: return {1188000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};
    case 121: return {396000, 5120, 2380, 1996, 88, 2160, 40, 8, 10, true, true};
    case 122: return {396000, 5120, 2080, 1696, 88, 2160, 40, 8, 10, true, true};
    case 123: return {396000, 5120, 880, 664, 88, 2160, 40, 8, 10, true, true};
    case 124: return {742500, 5120, 1130, 746, 88, 2160, 315, 8, 10, true, true};
    case 125: return {742500, 5120, 1480, 1096, 88, 2160, 90, 8, 10, true, true};
    case 126: return {742500, 5120, 380, 164, 88, 2160, 90, 8, 10, true, true};
    default: return {};
  }
}

constexpr bool ctaSvdIsNative(uint8_t svd) { return svd >= 129 && svd <= 192; }

constexpr uint8_t ctaVic(uint8_t svd)
{
  if (svd == 128 || svd >= 254) return 0;
  return ctaSvdIsNative(svd) ? uint8_t(svd & 0x7f) : svd;
}

inline EdidStatus appendSvd(EdidInfo &info, uint8_t svd)
{
  const uint8_t vic = ctaVic(svd);
  if (!vic) return EdidStatus::Ok; // reserved SVD
  if (ctaSvdIsNative(svd)) info.nativeVicBits |= uint64_t{1} << (vic - 1);
  if (info.hasVic(vic)) return EdidStatus::Ok;
  info.vicBits[vic / 32] |= uint32_t{1} << (vic % 32);
  const DpTiming timing = vicTiming(vic);
  if (timing.pixelKhz && info.modeCount < EdidInfo::kMaxModes)
    info.modes[info.modeCount++] = {timing, vic};
  return EdidStatus::Ok;
}

inline EdidStatus parseHdmiVsdb(EdidInfo &info, const uint8_t *payload, size_t length)
{
  if (length < 3) return EdidStatus::BadExtension;
  if (payload[0] != 0x03 || payload[1] != 0x0c || payload[2] != 0x00) return EdidStatus::Ok;
  if (length < 5) return EdidStatus::BadExtension;  // OUI and physical address
  if (length < 8) return EdidStatus::Ok;

  const uint8_t flags = payload[7];
  if ((flags & 0xc0) == 0x40) return EdidStatus::BadExtension;
  const size_t video = 8 + ((flags & 0x80) ? 2 : 0) + ((flags & 0x40) ? 2 : 0);
  if (video > length) return EdidStatus::BadExtension;
  if (!(flags & 0x20)) return EdidStatus::Ok;
  if (length - video < 2) return EdidStatus::BadExtension;
  const unsigned vicLength = payload[video + 1] >> 5, stereoLength = payload[video + 1] & 31;
  if (vicLength + stereoLength > length - video - 2) return EdidStatus::BadExtension;
  constexpr uint8_t ctaVics[] = {95, 94, 93, 98};
  for (unsigned i = 0; i < vicLength; ++i) {
    const unsigned vic = payload[video + 2 + i];
    if (vic < 1 || vic > sizeof ctaVics) continue;
    info.hdmiVicBits |= uint8_t(1u << (vic - 1));
    const EdidStatus status = appendSvd(info, ctaVics[vic - 1]);
    if (status != EdidStatus::Ok) return status;
  }
  return EdidStatus::Ok;
}

inline EdidStatus appendDisplayIdTiming(EdidInfo &info, const uint8_t *dtd, bool type7, unsigned revision)
{
  const uint32_t clock = 1u + (uint32_t(dtd[0]) | (uint32_t(dtd[1]) << 8) | (uint32_t(dtd[2]) << 16));
  // Width and total validation below also rejects zero from a 65536 encoded field.
  const DpTiming timing{
    clock * (type7 ? 1u : 10u),
    uint16_t(le16(dtd + 4) + 1), uint16_t(le16(dtd + 6) + 1),
    uint16_t((le16(dtd + 8) & 0x7fff) + 1), uint16_t(le16(dtd + 10) + 1),
    uint16_t(le16(dtd + 12) + 1), uint16_t(le16(dtd + 14) + 1),
    uint16_t((le16(dtd + 16) & 0x7fff) + 1), uint16_t(le16(dtd + 18) + 1),
    bool(dtd[9] & 0x80), bool(dtd[17] & 0x80), true, bool(dtd[3] & 0x10),
  };
  if (!validDpTiming(timing)) return EdidStatus::BadTiming;
  if (info.modeCount < EdidInfo::kMaxModes) {
    // DisplayID Type VII revision 2 repurposes the preferred bit for YCbCr 4:2:0.
    const bool flag = dtd[3] & 0x80;
    const bool y420 = type7 && revision >= 2 && flag;
    info.modes[info.modeCount++] = {timing, 0, !y420, flag && !y420};
  }
  return EdidStatus::Ok;
}

inline EdidStatus parseCta(EdidInfo &info, const uint8_t *block)
{
  constexpr size_t end = kEdidBlockBytes - 1;  // checksum byte, excluded
  const unsigned revision = block[1];
  const size_t start = block[2];
  if (!revision || revision > 3 || (revision == 1 && block[3])) return EdidStatus::BadExtension;
  info.underscan |= bool(block[3] & 0x80);
  info.basicAudio |= bool(block[3] & 0x40);
  info.ycbcr444 |= bool(block[3] & 0x20);
  info.ycbcr422 |= bool(block[3] & 0x10);
  if (!start) return allZero(block + 4, end - 4) ? EdidStatus::Ok : EdidStatus::BadExtension;
  if (start < 4 || start > end) return EdidStatus::BadExtension;

  size_t offset = start;
  while (end - offset >= kDescriptorBytes && !allZero(block + offset, kDescriptorBytes)) {
    const uint8_t *descriptor = block + offset;
    if (!isDisplayDescriptor(descriptor)) {
      const EdidStatus status = appendDtd(info, descriptor);
      if (status != EdidStatus::Ok) return status;
    }
    offset += kDescriptorBytes;
  }
  // Ignore residue after complete DTDs or a zero descriptor. A nonzero
  // first descriptor that runs into the checksum is actually truncated.
  if (offset == start && end - offset < kDescriptorBytes && !allZero(block + offset, end - offset))
    return EdidStatus::BadExtension;

  // Revisions 1 and 2 reserve the area before the DTDs. Revision 3 frames it as data blocks.
  if (revision < 3) return allZero(block + 4, start - 4) ? EdidStatus::Ok : EdidStatus::BadExtension;
  for (offset = 4; offset < start;) {
    const uint8_t header = block[offset++];
    if (!header) break; // end of data blocks, ignore padding
    const size_t length = header & 31;
    const unsigned tag = header >> 5;
    if (!length || length > start - offset || !tag) return EdidStatus::BadExtension;
    if (tag == 1) {
      if (length % 3) return EdidStatus::BadExtension;
      info.audioDataBlock = true;
    } else if (tag == 2) {
      for (size_t i = 0; i < length; ++i) {
        const EdidStatus status = appendSvd(info, block[offset + i]);
        if (status != EdidStatus::Ok) return status;
      }
    } else if (tag == 3) {
      const EdidStatus status = parseHdmiVsdb(info, block + offset, length);
      if (status != EdidStatus::Ok) return status;
    } else if (tag == 7 && block[offset] == 0x22) {
      // CTA-861-H Section 7.5.17 Type VII Video Timing Data Block (T7VTDB):
      // byte 1 = 0x22, byte 2 bits 2:0 = T7_M_block_version (bits 7:3 reserved), followed by 20-byte Type VII descriptor(s).
      constexpr size_t kT7DescriptorBytes = 20;
      if (length < 2 + kT7DescriptorBytes || (length - 2) % kT7DescriptorBytes) return EdidStatus::BadExtension;
      const unsigned t7Rev = block[offset + 1] & 7;
      for (size_t i = 2; i < length; i += kT7DescriptorBytes) {
        const EdidStatus status = appendDisplayIdTiming(info, block + offset + i, true, t7Rev);
        if (status != EdidStatus::Ok) return status;
      }
    }
    offset += length;
  }
  return EdidStatus::Ok;
}

inline EdidStatus parseDisplayIdTile(EdidTile &tile, const uint8_t *payload, size_t length)
{
  if (length != 22 || tile.columns) return EdidStatus::BadExtension;
  const uint8_t high = payload[3];
  tile.columns = uint8_t(1 + ((payload[1] >> 4) | ((high & 0xc0) >> 2)));
  tile.rows = uint8_t(1 + ((payload[1] & 15) | (high & 0x30)));
  tile.column = uint8_t((payload[2] >> 4) | ((high & 0x0c) << 2));
  tile.row = uint8_t((payload[2] & 15) | ((high & 3) << 4));
  if (tile.column >= tile.columns || tile.row >= tile.rows) return EdidStatus::BadExtension;
  tile.width = uint32_t(le16(payload + 4)) + 1;
  tile.height = uint32_t(le16(payload + 6)) + 1;
  tile.singleEnclosure = payload[0] & 0x80;
  for (size_t i = 0; i < sizeof tile.topologyId; ++i) tile.topologyId[i] = payload[13 + i];
  return EdidStatus::Ok;
}

inline EdidStatus parseDisplayId(EdidInfo &info, const uint8_t *block)
{
  const size_t end = 5 + size_t(block[2]); // DisplayID checksum follows the payload
  if (end >= kEdidBlockBytes - 1) return EdidStatus::BadExtension;
  unsigned checksum = 0;
  for (size_t i = 1; i <= end; ++i) checksum += block[i];
  if (checksum & 0xff) return EdidStatus::BadChecksum;
  if (!allZero(block + end + 1, kEdidBlockBytes - 2 - end)) return EdidStatus::BadExtension;

  const unsigned version = block[1] >> 4;
  for (size_t offset = 5; offset < end;) {
    // Sinks declare the whole 121-byte payload and zero-fill what their blocks leave (empty tag-0 blocks of 3 bytes); a zero
    // remainder shorter than a block header ends the section, as in Linux's displayid_iter_block. Other bytes stay malformed.
    if (end - offset < 3) {
      if (!allZero(block + offset, end - offset)) return EdidStatus::BadExtension;
      break;
    }
    const unsigned tag = block[offset], revision = block[offset + 1], length = block[offset + 2];
    offset += 3;
    if (length > end - offset) return EdidStatus::BadExtension;
    // DisplayID v1.3 Errata E9 backported Type VII (0x22), and v2.0 sinks may carry Type I (0x03), as in Linux drm_edid.c.
    if ((version == 1 || version == 2) && (tag == 0x03 || tag == 0x22)) {
      const bool type7 = tag == 0x22;
      const size_t stride = 20 + (type7 ? ((revision >> 4) & 7) : 0);
      if (!length || length % stride) return EdidStatus::BadExtension;
      for (size_t i = 0; i < length; i += stride) {
        const EdidStatus status = appendDisplayIdTiming(info, block + offset + i, type7, revision & 7);
        if (status != EdidStatus::Ok) return status;
      }
    } else if ((version == 1 || version == 2) && (tag == 0x12 || tag == 0x28)) {
      const EdidStatus status = parseDisplayIdTile(info.tile, block + offset, length);
      if (status != EdidStatus::Ok) return status;
    }
    offset += length;
  }
  return EdidStatus::Ok;
}

inline EdidStatus parseEdidBlocks(const uint8_t *bytes, size_t blocks, bool exactExtensionCount, EdidInfo &info)
{
  info.clear();
  const auto fail = [&](EdidStatus s) {
    info.clear();
    return s;
  };
  if (!bytes || !blocks || blocks > kEdidMaxBlocks) return EdidStatus::InvalidSize;
  if (exactExtensionCount && size_t(bytes[126]) + 1 != blocks) return EdidStatus::InvalidSize;

  if (!edidHeaderOk(bytes)) return EdidStatus::BadHeader;
  const size_t length = blocks * kEdidBlockBytes;
  for (size_t offset = 0; offset < length; offset += kEdidBlockBytes)
    if (!edidChecksumOk(bytes + offset)) return EdidStatus::BadChecksum;
  if (bytes[18] != 1 || (bytes[19] != 3 && bytes[19] != 4)) return EdidStatus::UnsupportedVersion;

  const unsigned pnp = (unsigned(bytes[8]) << 8) | bytes[9];
  bool namedVendor = !(pnp & 0x8000);
  for (unsigned i = 0; i < 3; ++i) {
    const unsigned letter = (pnp >> (10 - 5 * i)) & 31;
    namedVendor &= letter >= 1 && letter <= 26;
    info.manufacturer[i] = namedVendor ? char('A' + letter - 1) : 0;
  }
  if (!namedVendor) for (auto &letter : info.manufacturer) letter = 0;
  info.vendorCode = uint16_t(pnp);
  info.serial = uint32_t(bytes[12]) | uint32_t(bytes[13]) << 8 |
                uint32_t(bytes[14]) << 16 | uint32_t(bytes[15]) << 24;
  info.week = bytes[16];
  info.year = 1990 + bytes[17];
  info.productCode = le16(bytes + 10);
  info.digitalInput = bytes[20] & 0x80;
  if (bytes[21] && bytes[22]) {
    info.widthMm = uint16_t(bytes[21] * 10);
    info.heightMm = uint16_t(bytes[22] * 10);
  }
  info.extensionCount = uint8_t(blocks - 1);
  size_t firstBaseDtd = EdidInfo::kNoMode;
  for (size_t i = 0; i < 4; ++i) {
    const uint8_t *descriptor = bytes + 54 + i * kDescriptorBytes;
    if (isDisplayDescriptor(descriptor)) {
      if (descriptor[3] == 0xfc) {
        unsigned n = 0;
        for (; n < 13 && descriptor[5 + n] >= 0x20 && descriptor[5 + n] <= 0x7e; ++n)
          info.name.text[n] = char(descriptor[5 + n]);
        while (n && info.name.text[n - 1] == ' ') --n;
        info.name.text[n] = 0;
      }
      continue;
    }
    const size_t index = info.modeCount;
    const EdidStatus status = appendDtd(info, descriptor);
    if (status != EdidStatus::Ok) return fail(status);
    if (firstBaseDtd == EdidInfo::kNoMode) firstBaseDtd = index;
  }
  if ((bytes[24] & 0x02) && firstBaseDtd != EdidInfo::kNoMode) info.preferredMode = firstBaseDtd;
  if (firstBaseDtd != EdidInfo::kNoMode && (bytes[19] >= 4 || (bytes[24] & 0x02)))
    info.modes[firstBaseDtd].preferred = true;
  unsigned displayIdVersion = 0, displayIdSectionsLeft = 0;
  for (size_t offset = kEdidBlockBytes; offset < length; offset += kEdidBlockBytes) {
    const uint8_t *block = bytes + offset;
    EdidStatus status = EdidStatus::Ok;
    if (!block[0]) return fail(EdidStatus::BadExtension);
    if (block[0] == 2) status = parseCta(info, block);
    if (block[0] == 0x70) {
      // A block that no earlier section announced starts a section of its own (Linux reads every DisplayID extension and
      // checks neither the product type nor the extension count: sinks ship product type 0 in a lone base section).
      if (!displayIdSectionsLeft) {
        if (!block[1]) return fail(EdidStatus::BadExtension);
        displayIdVersion = block[1];
        displayIdSectionsLeft = block[4];
      } else {
        if (block[1] != displayIdVersion || block[3] || block[4])
          return fail(EdidStatus::BadExtension);
        --displayIdSectionsLeft;
      }
      status = parseDisplayId(info, block);
    }
    if (status != EdidStatus::Ok) return fail(status);
  }
  if (displayIdSectionsLeft) return fail(EdidStatus::BadExtension);
  if (!info.modeCount) return fail(EdidStatus::BadTiming);
  return EdidStatus::Ok;
}

} // namespace edid_detail

// Expects exactly the declared blocks, including the base. Clears info on every failure.
inline EdidStatus parseEdid(const uint8_t *bytes, size_t length, EdidInfo &info)
{
  info.clear();
  if (!bytes || length < kEdidBlockBytes || length > kEdidMaxBytes || length % kEdidBlockBytes)
    return EdidStatus::InvalidSize;
  return edid_detail::parseEdidBlocks(bytes, length / kEdidBlockBytes, true, info);
}

// The wire image stays intact for D3 and automated test replies. Never repair a
// bad base checksum. A malformed extension (including a broken multi-section
// DisplayID) can only discard itself and the suffix that depends on it.
inline EdidStatus parseEdidPrefix(const uint8_t *raw, size_t received, EdidInfo &info)
{
  info.clear();
  if (!raw || received < kEdidBlockBytes) return EdidStatus::InvalidSize;
  if (!edid_detail::edidHeaderOk(raw)) return EdidStatus::BadHeader;
  if (!edid_detail::edidChecksumOk(raw)) return EdidStatus::BadChecksum;
  size_t blocks = received / kEdidBlockBytes;
  if (blocks > kEdidMaxBlocks) blocks = kEdidMaxBlocks;
  if (blocks > size_t(raw[126]) + 1) blocks = size_t(raw[126]) + 1;
  for (;;) {
    const auto status = edid_detail::parseEdidBlocks(raw, blocks, false, info);
    if (status == EdidStatus::Ok || blocks == 1) return status;
    --blocks;
  }
}

// Preferred detailed timing first; then the other fitting timings by descending pixel clock (the largest video timing
// the link budget carries), higher refresh at equal clock, detailed timings before VICs, then EDID / advertisement order.
inline const EdidMode *preferredFittingMode(const EdidInfo &info, DpLink link)
{
  if (info.modeCount > EdidInfo::kMaxModes || info.tile.multiTile()) return nullptr;
  const auto fits = [&](size_t i) {
    const EdidMode &mode = info.modes[i];
    return mode.rgb && dpStreamFits(mode.timing, link);
  };
  if (info.preferredMode < info.modeCount && fits(info.preferredMode)) return &info.modes[info.preferredMode];
  size_t best = EdidInfo::kNoMode;
  for (size_t i = 0; i < info.modeCount; ++i) {
    if (i == info.preferredMode || !fits(i)) continue;
    if (best == EdidInfo::kNoMode) {
      best = i;
      continue;
    }
    const EdidMode &a = info.modes[i], &b = info.modes[best];
    if (a.timing.pixelKhz != b.timing.pixelKhz) {
      if (a.timing.pixelKhz > b.timing.pixelKhz) best = i;
    } else {
      const uint64_t aPixels = uint64_t(a.timing.hActive + a.timing.hBlank) * (a.timing.vActive + a.timing.vBlank);
      const uint64_t bPixels = uint64_t(b.timing.hActive + b.timing.hBlank) * (b.timing.vActive + b.timing.vBlank);
      if (aPixels != bPixels) {
        if (aPixels < bPixels) best = i;
      } else if ((a.vic != 0) != (b.vic != 0)) {
        if (a.vic == 0) best = i;
      }
    }
  }
  return best == EdidInfo::kNoMode ? nullptr : &info.modes[best];
}

} // namespace pianodp
