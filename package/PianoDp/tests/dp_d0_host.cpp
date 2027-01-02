// SPDX-License-Identifier: GPL-2.0-or-later
// Run run-dp-host.sh to generate DpQmpTables.h and run both sanitized host tests.
// After generating that header in /tmp, the standalone build from this directory is:
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I/tmp dp_d0_host.cpp -o /tmp/dp_d0_host && /tmp/dp_d0_host
#include "DpHotplug.h"
#include "DpQmpPhy.h"
#include "gpl-2.0-only/DpDsc.h"
#include "gpl-2.0-only/DpStreamMath.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

using namespace pianodp;
using namespace sm8750dp;
using Pattern = DpTrainingPattern;
using Aux = DpAuxStatus;
using Train = DpTrainStatus;
using Edid = EdidStatus;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static constexpr DpTiming k1080p60{148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
static constexpr DpTiming k1440p60{241500, 2560, 160, 48, 32, 1440, 41, 3, 5, true, false};
static constexpr DpTiming k1440p120{497750, 2560, 160, 48, 32, 1440, 85, 3, 5, true, false};
static constexpr DpTiming k4k30{297000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};
static constexpr DpTiming k4k60Rb{533250, 3840, 160, 48, 32, 2160, 62, 3, 5, true, false};
static constexpr DpTiming k4k60Cta{594000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};
static constexpr DpTiming k4k120Cta{1188000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};

using Block = std::array<uint8_t, kEdidBlockBytes>;
using Descriptor = std::array<uint8_t, 18>;

static bool sameTiming(const DpTiming &a, const DpTiming &b)
{
  return a.pixelKhz == b.pixelKhz && a.hActive == b.hActive && a.hBlank == b.hBlank &&
         a.hSyncOffset == b.hSyncOffset && a.hSyncWidth == b.hSyncWidth &&
         a.vActive == b.vActive && a.vBlank == b.vBlank &&
         a.vSyncOffset == b.vSyncOffset && a.vSyncWidth == b.vSyncWidth &&
         a.hSyncPositive == b.hSyncPositive && a.vSyncPositive == b.vSyncPositive &&
         a.separateSync == b.separateSync && a.interlaced == b.interlaced;
}

static void seal(uint8_t *block)
{
  uint8_t sum = 0;
  for (size_t i = 0; i < kEdidBlockBytes - 1; ++i) sum = uint8_t(sum + block[i]);
  block[kEdidBlockBytes - 1] = uint8_t(0 - sum);
}

// Encode synthetic DTDs in the EDID 1.4 wire format, with zero borders.
static Descriptor wireDtd(const DpTiming &t)
{
  const uint32_t clock = t.pixelKhz / 10;
  return {uint8_t(clock), uint8_t(clock >> 8), uint8_t(t.hActive), uint8_t(t.hBlank),
          uint8_t((t.hActive >> 8) << 4 | (t.hBlank >> 8)), uint8_t(t.vActive), uint8_t(t.vBlank),
          uint8_t((t.vActive >> 8) << 4 | (t.vBlank >> 8)), uint8_t(t.hSyncOffset), uint8_t(t.hSyncWidth),
          uint8_t((t.vSyncOffset & 15) << 4 | (t.vSyncWidth & 15)),
          uint8_t((t.hSyncOffset >> 8) << 6 | (t.hSyncWidth >> 8) << 4 |
                  (t.vSyncOffset >> 4) << 2 | (t.vSyncWidth >> 4)),
          0, 0, 0, 0, 0,
          uint8_t((t.separateSync ? 0x18 : 0) | (t.hSyncPositive ? 2 : 0) |
                  (t.vSyncPositive ? 4 : 0) | (t.interlaced ? 0x80 : 0))};
}

static void putDtd(Block &block, size_t offset, const DpTiming &timing)
{
  const auto dtd = wireDtd(timing);
  std::copy(dtd.begin(), dtd.end(), block.begin() + offset);
}

static Block baseBlock(const DpTiming &preferred, uint8_t extensions = 0)
{
  Block block{0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
  constexpr uint16_t pnp = (20 << 10) | (19 << 5) | 20; // synthetic TST
  block[8] = uint8_t(pnp >> 8);
  block[9] = uint8_t(pnp);
  block[10] = 0x34;
  block[11] = 0x12;
  block[16] = 1;
  block[17] = 36;
  block[18] = 1;
  block[19] = 4;
  block[20] = 0xa5;  // digital DisplayPort, 8 bpc
  block[21] = 60;
  block[22] = 34;
  block[23] = 120;
  block[24] = 0x02;
  std::fill(block.begin() + 38, block.begin() + 54, 1); // unused standard timings
  putDtd(block, 54, preferred);
  for (size_t offset = 72; offset <= 108; offset += 18) block[offset + 3] = 0x10; // dummy descriptors
  block[126] = extensions;
  seal(block.data());
  return block;
}

static std::vector<uint8_t> wireEdid(std::initializer_list<Block> blocks)
{
  std::vector<uint8_t> bytes;
  for (const auto &block : blocks) bytes.insert(bytes.end(), block.begin(), block.end());
  return bytes;
}

static std::vector<uint8_t> multiBlockEdid()
{
  auto base = baseBlock(k4k60Rb, 3);
  putDtd(base, 72, k1440p60);
  seal(base.data());
  Block cta{2, 3, 12, 2, 0x23, 0x09, 0x07, 0x07, 0x43, 97, 95, 0x90};
  putDtd(cta, 12, k1080p60);
  seal(cta.data());
  // A duplicate VIC, a valid extended VIC, and one near the native-flag boundary.
  Block cta2{2, 3, 8, 2, 0x43, 16, 193, 192};
  seal(cta2.data());
  Block otherExtension{0xf0, 2, 2}; // opaque block map
  seal(otherExtension.data());
  return wireEdid({base, cta, cta2, otherExtension});
}

static void testEdidTimings()
{
  EdidInfo info;
  for (const auto &mode : {k1080p60, k1440p60, k4k60Rb}) {
    const auto block = baseBlock(mode);
    CHECK(parseEdid(block.data(), block.size(), info) == Edid::Ok);
    CHECK(std::strcmp(info.manufacturer, "TST") == 0 && info.productCode == 0x1234);
    CHECK(info.widthMm == 600 && info.heightMm == 340);
    CHECK(info.extensionCount == 0 && info.modeCount == 1);
    CHECK(sameTiming(info.modes[0].timing, mode));
  }
  for (const auto &size : {std::array{0, 0}, std::array{79, 0}, std::array{0, 79}}) {
    auto block = baseBlock(k1080p60);
    block[21] = uint8_t(size[0]);
    block[22] = uint8_t(size[1]);
    seal(block.data());
    CHECK(parseEdid(block.data(), block.size(), info) == Edid::Ok && !info.widthMm && !info.heightMm);
  }
  constexpr DpTiming wideSync{400000, 2048, 1300, 390, 511, 1024, 300, 42, 33, false, true, true, true};
  const auto block = baseBlock(wideSync);
  CHECK(parseEdid(block.data(), block.size(), info) == Edid::Ok);
  CHECK(sameTiming(info.modes[0].timing, wideSync));

  const auto bytes = multiBlockEdid();
  CHECK(parseEdid(bytes.data(), bytes.size(), info) == Edid::Ok);
  CHECK(info.extensionCount == 3 && info.modeCount == 7);
  CHECK(info.hasVic(16) && info.nativeVic(16) && info.hasVic(64) && info.nativeVic(64));
  CHECK(info.hasVic(193) && !info.nativeVic(193) && !info.hasVic(0) && !info.hasVic(255));
  CHECK(!info.nativeVic(97) && info.modes[3].vic == 97 && info.modes[4].vic == 95 &&
        info.modes[5].vic == 16 && info.modes[6].vic == 64);
  CHECK(sameTiming(info.modes[0].timing, k4k60Rb) && sameTiming(info.modes[1].timing, k1440p60));
  CHECK(!info.modes[2].vic && sameTiming(info.modes[2].timing, k1080p60));
  CHECK(sameTiming(info.modes[3].timing, k4k60Cta) && sameTiming(info.modes[4].timing, k4k30));
  CHECK(sameTiming(info.modes[5].timing, k1080p60) && info.modes[6].timing.pixelKhz == 297000 &&
        info.modes[6].timing.hActive == 1920 && info.modes[6].timing.vActive == 1080);

  auto fullBase = baseBlock(k1080p60, 3);
  for (size_t offset = 72; offset <= 108; offset += 18) putDtd(fullBase, offset, k1440p60);
  seal(fullBase.data());
  Block fullCta{2, 3, 15, 2, 0x4a, 16, 93, 94, 95, 97, 98, 105, 107, 118, 120};
  for (size_t offset = 15; offset <= 105; offset += 18) putDtd(fullCta, offset, k4k30);
  seal(fullCta.data());
  const auto full = wireEdid({fullBase, fullCta, fullCta, fullCta});
  CHECK(parseEdid(full.data(), full.size(), info) == Edid::Ok && info.modeCount == 32);

  // Gaming monitors advertising >= 64 valid timings across base + extensions fill EdidInfo::kMaxModes (64)
  // and cleanly cap extra valid timings instead of failing the EDID parse.
  {
    static constexpr uint8_t kAllKnownVics[] = {
      1, 4, 16, 19, 31, 32, 33, 34, 41, 47, 63, 64, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78,
      86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107,
      117, 118, 119, 120, 121, 122, 123, 124, 125, 126,
    };
    static_assert(std::size(kAllKnownVics) == 55);
    auto base64 = baseBlock(k1080p60, 2);
    for (size_t idx = 0; idx < 3; ++idx) {
      auto t = k1440p60;
      t.pixelKhz += uint32_t((idx + 1) * 10);
      putDtd(base64, 72 + 18 * idx, t);
    }
    seal(base64.data());
    Block ctaVics{2, 3, 61, 2};
    ctaVics[4] = uint8_t(0x40 | 30);
    std::copy_n(kAllKnownVics, 30, ctaVics.begin() + 5);
    ctaVics[35] = uint8_t(0x40 | 25);
    std::copy_n(kAllKnownVics + 30, 25, ctaVics.begin() + 36);
    for (size_t idx = 0; idx < 3; ++idx) {
      auto t = k4k30;
      t.pixelKhz += uint32_t((idx + 1) * 10);
      putDtd(ctaVics, 61 + 18 * idx, t);
    }
    seal(ctaVics.data());
    for (size_t extraDtds : {2u, 6u}) {
      Block ctaMore{2, 3, 4, 2};
      for (size_t idx = 0; idx < extraDtds; ++idx) {
        auto t = k4k60Rb;
        t.pixelKhz += uint32_t((idx + 1) * 10);
        putDtd(ctaMore, 4 + 18 * idx, t);
      }
      seal(ctaMore.data());
      const auto large = wireEdid({base64, ctaVics, ctaMore});
      CHECK(parseEdid(large.data(), large.size(), info) == Edid::Ok);
      CHECK(info.modeCount == EdidInfo::kMaxModes && EdidInfo::kMaxModes == 64);
      for (uint8_t vic : kAllKnownVics) CHECK(info.hasVic(vic) && validDpTiming(edid_detail::vicTiming(vic)));
    }
  }

  for (const uint8_t revision : {1, 2, 3}) {
    Block cta{2, revision, 4};
    putDtd(cta, 4, k1440p60);
    seal(cta.data());
    const auto combined = wireEdid({baseBlock(k1080p60, 1), cta});
    CHECK(parseEdid(combined.data(), combined.size(), info) == Edid::Ok);
    CHECK(info.modeCount == 2 && sameTiming(info.modes[1].timing, k1440p60));
  }
  Block emptyCta{2, 3, 0};
  seal(emptyCta.data());
  const auto empty = wireEdid({baseBlock(k1080p60, 1), emptyCta});
  CHECK(parseEdid(empty.data(), empty.size(), info) == Edid::Ok && info.modeCount == 1);
}

// CTA-861 short video descriptors 118 and 120: the two 4K120 picture aspects at 1188 MHz (SVD 119 is 100/120 Hz).
static void testCta4k120()
{
  for (uint8_t vic : {uint8_t(118), uint8_t(120)}) {
    Block cta{2, 3, 6, 0, 0x41, vic};
    seal(cta.data());
    const auto bytes = wireEdid({baseBlock(k1080p60, 1), cta});
    EdidInfo info;
    CHECK(parseEdid(bytes.data(), bytes.size(), info) == Edid::Ok);
    CHECK(info.modeCount == 2 && info.hasVic(vic) && info.modes[1].vic == vic);
    CHECK(sameTiming(info.modes[1].timing, k4k120Cta) && validDpTiming(k4k120Cta));
  }
  // Both picture aspects in one block parse to two entries; a YCbCr 4:2:0-only VDB (tag 7, extended tag 0x0e) is not an RGB entry.
  Block both{2, 3, 7, 0, 0x42, 118, 120};
  seal(both.data());
  const auto two = wireEdid({baseBlock(k1080p60, 1), both});
  EdidInfo info;
  CHECK(parseEdid(two.data(), two.size(), info) == Edid::Ok && info.modeCount == 3);
  CHECK(info.hasVic(118) && info.hasVic(120) && sameTiming(info.modes[1].timing, k4k120Cta) &&
        sameTiming(info.modes[2].timing, k4k120Cta));
  Block y420{2, 3, 7, 0, 0xe2, 0x0e, 118};
  seal(y420.data());
  const auto only420 = wireEdid({baseBlock(k1080p60, 1), y420});
  CHECK(parseEdid(only420.data(), only420.size(), info) == Edid::Ok && info.modeCount == 1 && !info.hasVic(118));

  // 1188 MHz x 24 bits is 28.512 Gbit/s, more than four HBR3 lanes carry (25.92 Gbit/s): the mode is parsed but not offered
  // on Piano's one-pixel-a-clock RGB stream; the 1080p60 timing beside it is.
  EdidInfo edid;
  edid.modeCount = 2;
  edid.modes[0] = {k4k120Cta, 120};
  edid.modes[1] = {k1080p60, 16};
  const auto modes = buildDpExternalModes(edid, {kDpHbr3Khz, 4}, DpPixelFormat::Rgb8, kDpHbr3Khz);
  CHECK(modes.count == 1 && modes.modes[0].pixelHz == 148500000);
}

static void testMalformedEdid()
{
  const auto good = multiBlockEdid();
  EdidInfo info;
  CHECK(parseEdid(good.data(), good.size(), info) == Edid::Ok);
  CHECK(parseEdid(nullptr, good.size(), info) == Edid::InvalidSize && !info.modeCount);
  CHECK(parseEdid(good.data(), std::numeric_limits<size_t>::max(), info) == Edid::InvalidSize);
  // Test exact short buffers, so a stray read crosses the ASan allocation boundary.
  for (size_t length = 0; length < good.size(); ++length) {
    const std::vector<uint8_t> shortEdid(good.begin(), good.begin() + length);
    CHECK(parseEdid(shortEdid.data(), shortEdid.size(), info) == Edid::InvalidSize);
    const auto prefix = parseEdidPrefix(shortEdid.data(), shortEdid.size(), info);
    CHECK(length < 128 ? prefix == Edid::InvalidSize : prefix == Edid::Ok);
    if (length >= 128) CHECK(size_t(1 + info.extensionCount) <= length / 128);
  }
  auto oversized = good;
  oversized.resize(5 * kEdidBlockBytes);
  oversized[126] = 4;
  seal(oversized.data());
  CHECK(parseEdid(oversized.data(), oversized.size(), info) == Edid::InvalidSize);

  // What the change leaves readable: how many modes.
  Edid status;
  auto mutate = [&](size_t offset, uint8_t value) {
    auto bytes = good;
    bytes[offset] = value;
    seal(bytes.data() + offset / kEdidBlockBytes * kEdidBlockBytes);
    status = parseEdid(bytes.data(), bytes.size(), info);
    if (status != Edid::Ok) CHECK(!info.modeCount && !info.manufacturer[0] && !info.extensionCount);
    return info.modeCount;
  };
  CHECK(parseEdid(good.data(), good.size(), info) == Edid::Ok && info.modeCount == 7);
  CHECK(!mutate(1, 0x00) && status == Edid::BadHeader);
  CHECK(!mutate(19, 2) && status == Edid::UnsupportedVersion);
  CHECK(!mutate(126, 255) && status == Edid::InvalidSize);
  CHECK(!mutate(126, 0) && status == Edid::InvalidSize);
  CHECK(mutate(54 + 9, 0) == 6); // zero sync width
  CHECK(mutate(54 + 8, 250) == 6 && sameTiming(info.modes[0].timing, k1440p60)); // sync beyond blanking
  constexpr size_t without[] = {0, 4, 6, 7}; // the modes left when a block's checksum fails
  for (size_t block = 0; block < good.size(); block += kEdidBlockBytes) {
    auto bytes = good;
    bytes[block + 127] ^= 1;
    CHECK(parseEdid(bytes.data(), bytes.size(), info) == (block ? Edid::Ok : Edid::BadChecksum));
    CHECK(info.modeCount == without[block / kEdidBlockBytes]);
  }
  auto zeroClock = baseBlock(k1080p60);
  zeroClock[54] = zeroClock[55] = 0;
  seal(zeroClock.data());
  CHECK(parseEdid(zeroClock.data(), zeroClock.size(), info) == Edid::Ok && !info.modeCount);
  putDtd(zeroClock, 72, k1440p60);
  seal(zeroClock.data());
  CHECK(parseEdid(zeroClock.data(), zeroClock.size(), info) == Edid::Ok && info.modeCount == 1);
  auto anonymous = baseBlock(k1080p60);
  anonymous[8] = 0xff;
  seal(anonymous.data());
  CHECK(parseEdid(anonymous.data(), anonymous.size(), info) == Edid::Ok &&
        !info.manufacturer[0] && info.vendorCode == 0xff74 && info.modeCount == 1);

  const size_t cta = kEdidBlockBytes;
  CHECK(mutate(cta, 0) == 4);
  CHECK(mutate(cta + 1, 0) == 5); // no data blocks before revision 3
  for (const uint8_t offset : {0, 1, 3, 128, 255}) CHECK(mutate(cta + 2, offset) == 4);
  for (const uint8_t offset : {13, 110, 126, 127}) CHECK(mutate(cta + 2, offset) >= 5 && info.hasVic(97) && info.hasVic(95));
  CHECK(mutate(cta + 4, 0x3f) == 5); // DBC length crosses DTD boundary
  CHECK(mutate(cta + 8, 0)); // nonzero bytes after padding
  for (uint8_t reserved : {0, 128, 254, 255}) CHECK(mutate(cta + 9, reserved) == 6 && !info.hasVic(97));
  CHECK(mutate(cta + 12 + 9, 0) == 6);
  CHECK(mutate(cta + 126, 1) == 7); // nonzero padding

  // Exercise checksum-valid corruptions as well as arbitrary bytes and lengths.
  uint32_t random = 0x6bbf29a1;
  auto next = [&]() {
    random ^= random << 13;
    random ^= random >> 17;
    random ^= random << 5;
    return random;
  };
  for (unsigned iteration = 0; iteration < 5000; ++iteration) {
    std::vector<uint8_t> bytes(next() % (kEdidMaxBytes + 17));
    for (uint8_t &byte : bytes) byte = uint8_t(next());
    CHECK(parseEdid(bytes.data(), bytes.size(), info) != Edid::Ok);
    bytes = good;
    for (unsigned change = 0; change < 8; ++change) {
      const size_t offset = next() % bytes.size();
      bytes[offset] = uint8_t(next());
    }
    for (size_t offset = 0; offset < bytes.size(); offset += kEdidBlockBytes) seal(bytes.data() + offset);
    if (parseEdid(bytes.data(), bytes.size(), info) == Edid::Ok) {
      CHECK(info.modeCount <= EdidInfo::kMaxModes);
      for (size_t i = 0; i < info.modeCount; ++i) CHECK(validDpTiming(info.modes[i].timing));
    } else {
      CHECK(!info.modeCount);
    }
  }
}

static void testHdmiVsdb()
{
  const auto base = baseBlock(k1080p60, 1);
  EdidInfo info;
  auto parse = [&](Block cta) {
    seal(cta.data());
    const auto bytes = wireEdid({base, cta});
    return parseEdid(bytes.data(), bytes.size(), info);
  };
  for (uint8_t latency : {0x00, 0x80, 0xc0}) {
    const unsigned video = latency == 0 ? 8 : latency == 0x80 ? 10 : 12;
    const unsigned length = video + 6;
    Block cta{2, 3, uint8_t(5 + length + 4), 0};
    cta[4] = uint8_t(0x60 | length);
    cta[5] = 0x03;
    cta[6] = 0x0c;
    cta[8] = 0x10; // CEC physical address 1.0.0.0
    cta[12] = uint8_t(0x20 | latency);
    cta[5 + video + 1] = 4 << 5;
    for (uint8_t i = 1; i <= 4; ++i) cta[5 + video + 1 + i] = i;
    cta[5 + length] = 0x43;
    cta[6 + length] = 95; // deduplicate the CTA equivalent of HDMI VIC 1
    cta[7 + length] = 0x90;
    cta[8 + length] = 0xe1; // extended VIC 225, no native flag
    CHECK(parse(cta) == Edid::Ok && info.modeCount == 6 && info.hdmiVicBits == 15);
    CHECK(info.nativeVic(16) && !info.nativeVic(33) && info.hasVic(225));
    CHECK(info.modes[1].vic == 95 && sameTiming(info.modes[1].timing, k4k30));
    CHECK(info.modes[2].vic == 94 && info.modes[2].timing.hSyncOffset == 1056);
    CHECK(info.modes[3].vic == 93 && info.modes[3].timing.hSyncOffset == 1276);
    CHECK(info.modes[4].vic == 98 && info.modes[4].timing.hActive == 4096);

    auto bad = cta;
    bad[5 + video + 1] |= 1; // stereo length would run into the next block
    CHECK(parse(bad) == Edid::Ok && !info.hdmiVicBits && info.modeCount == 3);
    bad = cta;
    bad[5 + video + 2] = 5;
    CHECK(parse(bad) == Edid::Ok && info.hdmiVicBits == 14);
    bad = cta;
    bad[12] = 0x60; // interlaced latency without progressive latency
    CHECK(parse(bad) == Edid::Ok && !info.hdmiVicBits && info.modeCount == 3);
  }
  CHECK(parse(Block{2, 3, 10, 0, 0x65, 0x03, 0x0c, 0, 0x10, 0}) == Edid::Ok && !info.hdmiVicBits);
  CHECK(parse(Block{2, 3, 8, 0, 0x63, 0xd8, 0x5d, 0xc4}) == Edid::Ok && !info.hdmiVicBits);
  CHECK(parse(Block{2, 3, 9, 0, 0x64, 0x03, 0x0c, 0, 0x10}) == Edid::Ok && info.modeCount == 1);
  CHECK(parse(Block{2, 3, 13, 0, 0x68, 0x03, 0x0c, 0, 0x10, 0, 0, 0, 0x20}) == Edid::Ok && !info.hdmiVicBits);
  CHECK(parse(Block{2, 2, 6, 0, 0x41, 16}) == Edid::Ok && !info.hasVic(16));
}

static void sealDisplayId(Block &block)
{
  const size_t end = 5 + size_t(block[2]);
  uint8_t checksum = 0;
  for (size_t i = 1; i < end; ++i) checksum -= block[i];
  block[end] = checksum;
  seal(block.data());
}

static Block displayIdTimingBlock(bool type7)
{
  Block block{0x70, uint8_t(type7 ? 0x20 : 0x13), uint8_t(type7 ? 24 : 23), 3, 0,
              uint8_t(type7 ? 0x22 : 0x03), uint8_t(type7 ? 0x12 : 0), uint8_t(type7 ? 21 : 20)};
  // 2560x1440. Type VII adds one byte to the timing stride and uses a 1 kHz clock unit.
  const uint32_t clock = (type7 ? k1440p120.pixelKhz : k1440p60.pixelKhz / 10) - 1;
  block[8] = uint8_t(clock);
  block[9] = uint8_t(clock >> 8);
  block[10] = uint8_t(clock >> 16);
  const uint8_t fields[] = {0xff, 9, 159, 0, 47, 0x80, 31, 0, 0x9f, 5, uint8_t(type7 ? 84 : 40), 0, 2, 0, 4, 0};
  std::copy(std::begin(fields), std::end(fields), block.begin() + 12);
  sealDisplayId(block);
  return block;
}

static void testDisplayId()
{
  EdidInfo info;
  const auto base = baseBlock(k1080p60, 1);
  constexpr DpLink link{kDpHbr2Khz, 4};
  auto parse = [&](const Block &displayId) {
    const auto bytes = wireEdid({base, displayId});
    return parseEdid(bytes.data(), bytes.size(), info);
  };
  for (bool type7 : {false, true}) {
    const auto block = displayIdTimingBlock(type7);
    CHECK(parse(block) == Edid::Ok && info.modeCount == 2);
    CHECK(!info.modes[1].vic && info.modes[1].rgb &&
          sameTiming(info.modes[1].timing, type7 ? k1440p120 : k1440p60));
    const auto modes = buildDpExternalModes(info, link, DpPixelFormat::Rgb8);
    CHECK(modes.count == 2 && modes.modes[0].pixelHz == (type7 ? 497750000u : 241500000u) &&
          modes.modes[1].pixelHz == 148500000);

    auto special = block;
    special[11] = 0x80; // Type I preferred, Type VII rev 2 YCbCr 4:2:0
    sealDisplayId(special);
    CHECK(parse(special) == Edid::Ok && info.modes[1].rgb == !type7);
    CHECK(buildDpExternalModes(info, link, DpPixelFormat::Rgb8).count == (type7 ? 1u : 2u));
    special[11] = 0x10; // interlaced
    sealDisplayId(special);
    CHECK(parse(special) == Edid::Ok && info.modes[1].timing.interlaced);
    CHECK(buildDpExternalModes(info, link, DpPixelFormat::Rgb8).count == 1);

    for (uint8_t length : {0, 19, 22, 255}) {
      auto bad = block;
      bad[7] = length;
      sealDisplayId(bad);
      CHECK(parse(bad) == Edid::Ok && info.modeCount == 1);
    }
    auto bad = block;
    bad[12] = bad[13] = 0xff; // hActive = 65536
    sealDisplayId(bad);
    CHECK(parse(bad) == Edid::Ok && info.modeCount == 1);
    bad = block;
    bad[8] ^= 1;
    seal(bad.data()); // outer checksum passes while the DisplayID checksum fails
    CHECK(parse(bad) == Edid::Ok && info.modeCount == 1);
    bad = block;
    bad[126] = 1;
    seal(bad.data());
    CHECK(parse(bad) == Edid::Ok && info.modeCount == 2);

    Block tile{0x70, block[1], 25, 0, 0, uint8_t(type7 ? 0x28 : 0x12), 0, 22,
               0x80, 0x02, 0x01, 0xcc, 0x7f, 7, 0x6f, 8};
    tile[21] = 'T';
    tile[29] = 42;
    sealDisplayId(tile);
    auto first = block;
    first[4] = 1;
    sealDisplayId(first);
    auto sections = [&](const Block &last) {
      const auto bytes = wireEdid({baseBlock(k1080p60, 2), first, last});
      return parseEdid(bytes.data(), bytes.size(), info);
    };
    CHECK(sections(tile) == Edid::Ok && info.modeCount == 2 && info.tile.multiTile());
    CHECK(info.tile.columns == 49 && info.tile.rows == 3 && info.tile.column == 48 && info.tile.row == 1);
    CHECK(info.tile.width == 1920 && info.tile.height == 2160 && info.tile.singleEnclosure);
    CHECK(info.tile.topologyId[0] == 'T' && info.tile.topologyId[8] == 42);
    CHECK(!preferredFittingMode(info, link) && !buildDpExternalModes(info, link, DpPixelFormat::Rgb8).count);
    tile[7] = 21;
    sealDisplayId(tile);
    CHECK(sections(tile) == Edid::Ok && !info.tile.columns && info.modeCount == 2);
    tile[7] = 22;
    tile[10] = 0x11; // h tile location 49, outside 49 columns
    sealDisplayId(tile);
    CHECK(sections(tile) == Edid::Ok && !info.tile.columns && info.modeCount == 2);
    CHECK(parse(first) == Edid::Ok && info.modeCount == 2); // advertised continuation is missing
  }
  Block full{0x70, 0x20, 121, 3, 0, 0x7f, 0, 118}; // checksum at byte 126
  sealDisplayId(full);
  CHECK(parse(full) == Edid::Ok && info.modeCount == 1);
  full[2] = 122;
  seal(full.data());
  CHECK(parse(full) == Edid::Ok && info.modeCount == 1);

  // Sections as sinks ship them (Linux drm_displayid.c accepts each): the full 121-byte payload declared and zero-filled after
  // the blocks (a remainder shorter than a block header), product type 0 in a lone section, and two sections that each announce
  // no continuation. Bytes in a short remainder say nothing.
  for (bool type7 : {false, true}) {
    const auto timing = displayIdTimingBlock(type7);
    for (uint8_t payload : {uint8_t(timing[2] + 1), uint8_t(timing[2] + 2), uint8_t(121)}) {
      auto padded = timing;
      padded[5 + timing[2]] = 0;   // the old checksum byte is padding now
      padded[2] = payload;
      sealDisplayId(padded);
      CHECK(parse(padded) == Edid::Ok && info.modeCount == 2);
      CHECK(sameTiming(info.modes[1].timing, type7 ? k1440p120 : k1440p60));
      if ((payload - timing[2]) % 3 == 0) continue;
      padded[5 + payload - 1] = 0x01;   // the last payload byte: junk where padding belongs
      sealDisplayId(padded);
      CHECK(parse(padded) == Edid::Ok && info.modeCount == 2);
    }
    auto anyProduct = timing;
    anyProduct[3] = 0;
    sealDisplayId(anyProduct);
    CHECK(parse(anyProduct) == Edid::Ok && info.modeCount == 2);
    auto padded = anyProduct;
    padded[5 + timing[2]] = 0;
    padded[2] = 121;
    sealDisplayId(padded);
    const auto two = wireEdid({baseBlock(k1080p60, 2), timing, padded});
    CHECK(parseEdid(two.data(), two.size(), info) == Edid::Ok && info.modeCount == 3);
    auto announcing = timing;
    announcing[4] = 2;   // announces two continuations, only one follows
    sealDisplayId(announcing);
    const auto missing = wireEdid({baseBlock(k1080p60, 2), announcing, padded});
    CHECK(parseEdid(missing.data(), missing.size(), info) == Edid::Ok && info.modeCount == 3);
    auto version = timing;
    version[1] = 0;
    sealDisplayId(version);
    CHECK(parse(version) == Edid::Ok && info.modeCount == 1);
  }

  // Cross-version DisplayID support: DisplayID v1.3 Errata E9 Type VII (0x22) + tile (0x28),
  // and DisplayID v2.0 Type I (0x03) + tile (0x12).
  {
    Block did13Type7 = displayIdTimingBlock(true);
    did13Type7[5 + did13Type7[2]] = 0; // clear old checksum at byte 29 before shrinking payload 24 -> 23
    did13Type7[1] = 0x13;
    did13Type7[2] = 23;
    did13Type7[6] = 0x01; // Type VII rev 1 (20-byte stride): bit 7 is still Preferred, not YCbCr 4:2:0
    did13Type7[7] = 20;
    did13Type7[11] = 0x80;
    sealDisplayId(did13Type7);
    CHECK(parse(did13Type7) == Edid::Ok && info.modeCount == 2);
    CHECK(info.modes[1].rgb && info.modes[1].preferred && sameTiming(info.modes[1].timing, k1440p120));

    Block did20Type1 = displayIdTimingBlock(false);
    did20Type1[1] = 0x20;
    did20Type1[11] = 0x80;
    sealDisplayId(did20Type1);
    CHECK(parse(did20Type1) == Edid::Ok && info.modeCount == 2);
    CHECK(info.modes[1].rgb && info.modes[1].preferred && sameTiming(info.modes[1].timing, k1440p60));
  }

  // CTA-861-H Section 7.5.17 Extended Tag 0x22 (T7VTDB).
  {
    auto makeT7Cta = [](uint8_t revByte, uint8_t flags, uint8_t dbcLen = 22) {
      Block cta{2, 3, uint8_t(5 + dbcLen), 0, uint8_t((7u << 5) | dbcLen), 0x22, revByte};
      const uint32_t clock = k1440p120.pixelKhz - 1;
      cta[7] = uint8_t(clock);
      cta[8] = uint8_t(clock >> 8);
      cta[9] = uint8_t(clock >> 16);
      cta[10] = flags;
      const uint8_t fields[] = {0xff, 9, 159, 0, 47, 0x80, 31, 0, 0x9f, 5, 84, 0, 2, 0, 4, 0};
      std::copy(std::begin(fields), std::end(fields), cta.begin() + 11);
      if (5u + dbcLen < 27u) std::fill(cta.begin() + 5 + dbcLen, cta.begin() + 27, 0);
      seal(cta.data());
      return cta;
    };
    const auto okRev1 = wireEdid({base, makeT7Cta(0x01, 0x80)});
    CHECK(parseEdid(okRev1.data(), okRev1.size(), info) == Edid::Ok && info.modeCount == 2);
    CHECK(!info.modes[1].vic && info.modes[1].rgb && info.modes[1].preferred &&
          sameTiming(info.modes[1].timing, k1440p120));
    const auto y420Rev2 = wireEdid({base, makeT7Cta(0x02, 0x80)});
    CHECK(parseEdid(y420Rev2.data(), y420Rev2.size(), info) == Edid::Ok && info.modeCount == 2);
    CHECK(!info.modes[1].rgb && !info.modes[1].preferred);
    for (uint8_t badLen : {uint8_t(2), uint8_t(21), uint8_t(23)}) {
      const auto bad = wireEdid({base, makeT7Cta(0x11, 0x00, badLen)});
      CHECK(parseEdid(bad.data(), bad.size(), info) == Edid::Ok && info.modeCount == (badLen == 23 ? 2u : 1u));
    }
    Block badTiming = makeT7Cta(0x01, 0x00);
    badTiming[11] = badTiming[12] = 0xff; // hActive = 65536
    seal(badTiming.data());
    const auto badTimingWire = wireEdid({base, badTiming});
    CHECK(parseEdid(badTimingWire.data(), badTimingWire.size(), info) == Edid::Ok && info.modeCount == 1);
  }
}

// One item of a display's EDID that cannot be read costs that item, not the display or the blocks after it: an empty first detailed
// timing (the base block's second one counts), a data block with a wrong length before the native 5120x1440, and 3840x2160 at 120 Hz
// reported with a long blanking only (1360.8 MHz), which is sent with CTA-861's.
static void testOddItems()
{
  EdidInfo info;
  auto base = baseBlock(k1080p60, 2);
  base[54] = base[55] = 0;
  putDtd(base, 72, k1440p60);
  seal(base.data());
  Block cta{2, 3, 7, 0x40, 0x02, 0xe1, 0};
  seal(cta.data());
  constexpr DpTiming wide{469000, 5120, 160, 48, 32, 1440, 41, 3, 10, true, false};
  constexpr DpTiming slow120{1360800, 3840, 660, 48, 32, 2160, 360, 3, 10, true, false};
  Block did{0x70, 0x12, 43, 0, 0, 3, 1, 40};
  uint8_t *out = did.data() + 8;
  for (const DpTiming &t : {wide, slow120}) {
    const uint32_t clock = t.pixelKhz / 10 - 1;
    for (unsigned i = 0; i < 3; ++i) *out++ = uint8_t(clock >> 8 * i);
    *out++ = 0;
    for (const unsigned v : {t.hActive - 1u, t.hBlank - 1u, (t.hSyncOffset - 1u) | 0x8000u, t.hSyncWidth - 1u, t.vActive - 1u,
                             t.vBlank - 1u, t.vSyncOffset - 1u, t.vSyncWidth - 1u}) {
      *out++ = uint8_t(v);
      *out++ = uint8_t(v >> 8);
    }
  }
  sealDisplayId(did);
  const auto bytes = wireEdid({base, cta, did});
  CHECK(parseEdidPrefix(bytes.data(), bytes.size(), info) == Edid::Ok && info.modeCount == 3 && info.basicAudio);
  CHECK(sameTiming(info.modes[0].timing, k1440p60) && sameTiming(info.modes[1].timing, wide) &&
        sameTiming(info.modes[2].timing, slow120));

  constexpr DpLink link{kDpHbr2Khz, 4};
  const uint8_t dscCaps[16]{1, 0x21, 0, 0, 0x0a, 0, 1, 0, 0, 1, 2, 1, 8};
  const auto sink = sm8750dp::dpDscSinkCaps(dscCaps);
  auto modes = buildDpExternalModes(info, link, DpPixelFormat::Rgb8);
  CHECK(modes.count == 2 && modes.modes[0].horizontal.active == 5120);
  addCompressedModes(modes, info, link, sink);
  size_t fast = 0;
  while (fast < modes.count && modes.modes[fast].horizontal.active != 3840) ++fast;
  CHECK(modes.count == 3 && fast < modes.count && modes.modes[fast].dsc);
  CHECK(modes.modes[fast].pixelHz == 1188000000u && modes.modes[fast].refresh16_16 == 120u << 16);
}

static void testModeBudget()
{
  const auto bytes = multiBlockEdid();
  EdidInfo info;
  CHECK(parseEdid(bytes.data(), bytes.size(), info) == Edid::Ok);
  for (unsigned pin : {3, 4, 5, 6}) {
    const DpLink link{kDpHbr2Khz, pinInfo(uint8_t(pin)).lanes};
    const bool fourLanes = pin == 3 || pin == 5;
    CHECK(edidModeFits(k4k60Rb, link) == fourLanes && edidModeFits(k4k60Cta, link) == fourLanes);
    for (const auto &mode : {k1440p60, k4k30, k1080p60}) CHECK(edidModeFits(mode, link));
    CHECK(preferredFittingMode(info, link) == &info.modes[fourLanes ? 0 : 6]); // 4K60 preferred, else 1080p100 (higher refresh at 297 MHz)
  }
  CHECK(preferredFittingMode(info, {kDpRbrKhz, 4}) == &info.modes[2]);
  CHECK(edidModeFits(k1080p60, {kDpRbrKhz, 4}) && !edidModeFits(k1080p60, {kDpRbrKhz, 2}));
  CHECK(!edidModeFits(k1440p60, {kDpRbrKhz, 4}) && !edidModeFits(k4k30, {kDpRbrKhz, 4}));
  CHECK(!edidModeFits(k4k60Rb, {kDpHbrKhz, 4}));
  CHECK(!preferredFittingMode(info, {kDpRbrKhz, 1}));
  CHECK(edidModeFits(k1080p60, {kDpHbr3Khz, 4}) && !edidModeFits(k1080p60, {kDpHbr2Khz, 3}));

  Block cta{2, 3, 8, 1, 0x43, 97, 95, 16};
  seal(cta.data());
  const auto ctaOnlyFallback = wireEdid({baseBlock(k4k60Rb, 1), cta});
  CHECK(parseEdid(ctaOnlyFallback.data(), ctaOnlyFallback.size(), info) == Edid::Ok);
  const DpLink link{kDpHbr2Khz, 2};
  const EdidMode *mode = preferredFittingMode(info, link);
  CHECK(mode && mode->vic == 95);
  CHECK(mode && dpStreamFits(mode->timing, link));
}

using StatusBytes = std::array<uint8_t, 6>;
static constexpr StatusBytes kCrOk{0x11, 0x11};
static constexpr StatusBytes kEqOk{0x77, 0x77, 1};
static constexpr StatusBytes kCrPending{};

struct Script {
  DpLink link;
  std::vector<StatusBytes> cr{kCrOk};
  std::vector<StatusBytes> eq{kEqOk};
};

struct Fault {
  bool isWrite;
  uint32_t addr;
  Pattern pattern;
  Aux result;
  size_t size = 0;
  bool used = false;
};

// The sink checks wire transactions and indexes each scripted status by link,
// training phase, and poll. A short status ACK is represented explicitly.
struct Sink {
  explicit Sink(std::initializer_list<Script> attempts) : script(attempts) {}

  std::vector<Script> script;
  std::array<uint8_t, 16> caps{0x14, 0x14, 0xc4, 0x01, 0, 0, 1};
  std::array<uint8_t, 16> extendedCaps{};
  uint8_t fecCap = 0;
  std::array<uint8_t, 16> dscCaps{};
  std::vector<Fault> faults;
  std::vector<Pattern> patterns;
  std::vector<DpDrive> drives;
  std::vector<unsigned> delays;
  Pattern current = Pattern::Disabled;
  size_t attempt = 0, polls = 0;
  unsigned reads = 0, writes = 0, disableWrites = 0;
  bool failPhy = false;

  Aux inject(bool isWrite, uint32_t addr, size_t size)
  {
    for (auto &fault : faults) {
      if (fault.isWrite == isWrite && fault.addr == addr && fault.pattern == current &&
          (!fault.size || fault.size == size) && !fault.used) {
        fault.used = true;
        return fault.result;
      }
    }
    return Aux::Ack;
  }

  Aux auxRead(uint32_t addr, uint8_t *data, size_t size)
  {
    ++reads;
    if (const auto fault = inject(false, addr, size); fault != Aux::Ack) return fault;
    if (addr == 0 && size == caps.size()) {
      std::copy(caps.begin(), caps.end(), data);
      return Aux::Ack;
    }
    if (addr == 0x2200 && size == extendedCaps.size()) {
      CHECK(caps[14] & 0x80);
      std::copy(extendedCaps.begin(), extendedCaps.end(), data);
      return Aux::Ack;
    }
    if (addr == 0x090 && size == 1) {
      data[0] = fecCap;
      return Aux::Ack;
    }
    if (addr == 0x060 && size == dscCaps.size()) {
      std::copy(dscCaps.begin(), dscCaps.end(), data);
      return Aux::Ack;
    }
    if (addr == 0x202 && size == 6 && attempt && attempt <= script.size()) {
      const auto &step = script[attempt - 1];
      const auto &responses = current == Pattern::Tps1 ? step.cr : step.eq;
      if (polls < responses.size()) {
        const auto &response = responses[polls++];
        std::copy(response.begin(), response.end(), data);
        return Aux::Ack;
      }
    }
    CHECK(false && "unexpected AUX read or excessive polls");
    return Aux::IoError;
  }

  Aux auxWrite(uint32_t addr, const uint8_t *data, size_t size)
  {
    ++writes;
    if (addr == 0x102 && size == 1 && data[0] == 0) ++disableWrites;
    if (const auto fault = inject(true, addr, size); fault != Aux::Ack) {
      attempt += addr == 0x100;
      return fault;
    }
    if (addr == 0x100 && size == 2 && attempt < script.size()) {
      const DpLink link = script[attempt++].link;
      CHECK(uint32_t(data[0]) * 27000 == link.rateKhz);
      CHECK((data[1] & 0x1f) == link.lanes && (data[1] & 0x80) == (caps[2] & 0x80));
      return Aux::Ack;
    }
    if (addr == 0x107 && size == 2) {
      CHECK(data[0] == (caps[3] & 1 ? 0x10 : 0) && data[1] == 1);
      return Aux::Ack;
    }
    if (addr == 0x102 && size == 1 && data[0] == 0) return Aux::Ack;
    if ((addr == 0x102 || addr == 0x103) && attempt && !drives.empty()) {
      const auto link = script[attempt - 1].link;
      size_t firstLane = 0;
      if (addr == 0x102 && size) {
        const uint8_t encoded[] = {0, 0x21, 0x22, 0x23, 7};
        CHECK(data[0] == encoded[unsigned(current)]);
        firstLane = 1;
      }
      CHECK(size == firstLane + link.lanes);
      const auto [swing, pre] = drives.back();
      const unsigned laneSet = swing | (swing == 3 ? 4 : 0) | (pre << 3) | (pre == 3 - swing ? 32 : 0);
      for (size_t i = firstLane; i < size; ++i) CHECK(data[i] == laneSet);
      return Aux::Ack;
    }
    CHECK(false && "unexpected AUX write");
    return Aux::IoError;
  }

  bool setPhy(uint32_t rate, unsigned lanes, unsigned swing, unsigned pre)
  {
    DpQmpPhySettings phy;
    CHECK(validDpLink({rate, lanes}) && (DpDrive{swing, pre} == clampDpDrive(swing, pre)));
    CHECK(lookupDpQmpPhy(rate, {swing, pre}, phy, kDpHbr3Khz));
    const size_t nextAttempt = current == Pattern::Disabled ? attempt : attempt - 1;
    CHECK(nextAttempt < script.size());
    if (nextAttempt < script.size()) {
      CHECK(rate == script[nextAttempt].link.rateKhz && lanes == script[nextAttempt].link.lanes);
    }
    if (current == Pattern::Disabled) CHECK(!swing && !pre);
    drives.push_back({swing, pre});
    return !failPhy;
  }

  void setPattern(Pattern pattern)
  {
    current = pattern;
    patterns.push_back(pattern);
    polls = 0;
  }

  void delayUs(unsigned delay) { delays.push_back(delay); }
};

static void testTrainSuccess()
{
  {
    Sink sink{{{kDpHbr2Khz, 4}}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.auxStatus == Aux::Ack && result.attempts == 1);
    CHECK(result.link.rateKhz == kDpHbr2Khz && result.link.lanes == 4);
    CHECK(result.enhancedFraming && result.downspread);
    CHECK((sink.patterns == std::vector{Pattern::Tps1, Pattern::Tps3, Pattern::Disabled}));
    CHECK((sink.delays == std::vector{100u, 400u}));
    CHECK(sink.reads == 3 && sink.writes == 5 && sink.disableWrites == 1);
  }
  {
    StatusBytes requestSwing2{0x11, 0x01, 0, 0, 0xc0, 0x20}; // lane 1 requests pre 3, lane 3 requests swing 2
    StatusBytes requestEq{0x77, 0x77, 0, 0, 0, 0x81};       // lanes 2/3 request swing 1 / pre 2 while alignment is pending
    Sink sink{{{kDpHbr2Khz, 4},
               {kCrPending, kCrPending, kCrPending, requestSwing2, kCrOk},
               {requestEq, kEqOk}}};
    CHECK(trainDpLink(sink, 4).status == Train::Trained);
    CHECK((sink.drives == std::vector<DpDrive>{{0, 0}, {2, 1}, {1, 2}}));
    CHECK(sink.delays.size() == 7);
  }
  {
    Sink sink{{{kDpHbr3Khz, 2}, {{0, 0, 0, 0, 0, 0xff}, {0x11}}, {{0x77, 0, 1}}}};
    sink.caps = {0x12, 0x0a, 0x84, 0, 0, 0, 1};
    sink.caps[14] = 0xff; // base interval is superseded by the extended block
    sink.extendedCaps = {0x14, 0x1e, 0x84, 0x80, 0, 0, 1};
    sink.extendedCaps[14] = 2;
    const auto result = trainDpLink(sink, 2);
    CHECK(result.status == Train::Trained && result.link.rateKhz == kDpHbr3Khz && result.link.lanes == 2);
    CHECK(!result.downspread && (sink.patterns == std::vector{Pattern::Tps1, Pattern::Tps4, Pattern::Disabled}));
    CHECK((sink.delays == std::vector{100u, 100u, 8000u}) && sink.reads == 5);
    CHECK((sink.drives == std::vector<DpDrive>{{0, 0}})); // Ignore inactive lanes 2 and 3.
  }
  {
    Sink sink{{{kDpRbrKhz, 1}, {{1}}, {{7, 0, 1}}}};
    sink.caps[0] = 0x11;
    sink.caps[1] = 0x06;
    sink.caps[2] = 1;
    sink.caps[14] = 1;
    CHECK(trainDpLink(sink, 4).status == Train::Trained &&
          (sink.patterns == std::vector{Pattern::Tps1, Pattern::Tps2, Pattern::Disabled}));
    CHECK((sink.delays == std::vector{4000u, 4000u}));
  }
}

// The sets drm_dsc_pps_payload_pack makes of 3840x2160 for DSC 1.2 and of 5120x2880 for DSC 1.1, four slices each.
static void testDsc()
{
  uint8_t caps[16]{1, 0x21, 0, 0, 0x0a, 0, 1, 0, 0, 1, 2, 1, 8};
  static constexpr uint8_t uhd[] = {
    0x12, 0x00, 0x00, 0x89, 0x30, 0x80, 0x08, 0x70, 0x0f, 0x00, 0x00, 0x6c, 0x03, 0xc0, 0x03, 0xc0, 0x02, 0x00, 0x02, 0xe0, 0x00, 0x20,
    0x0d, 0x8a, 0x00, 0x0d, 0x00, 0x0c, 0x00, 0xe6, 0x00, 0x88, 0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00, 0x06, 0x0b, 0x0b, 0x33,
    0x0e, 0x1c, 0x2a, 0x38, 0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b, 0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40, 0x09, 0xbe,
    0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xb6, 0x2a, 0xf4, 0x2a, 0xf4, 0x4b, 0x34, 0x63, 0x74};
  static constexpr uint8_t wide[] = {
    0x11, 0x00, 0x00, 0x88, 0x10, 0x80, 0x0b, 0x40, 0x14, 0x00, 0x00, 0x48, 0x05, 0x00, 0x05, 0x00, 0x02, 0x00, 0x03, 0x81, 0x00, 0x20,
    0x09, 0xe9, 0x00, 0x11, 0x00, 0x0c, 0x01, 0x5b, 0x00, 0x99, 0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00, 0x06, 0x0b, 0x0b, 0x33,
    0x0e, 0x1c, 0x2a, 0x38, 0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b, 0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40, 0x09, 0xbe,
    0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6, 0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4};
  uint8_t pps[kDpPpsBytes];
  DpDscConfig dsc = dpDscConfig(3840, 2160, 1188000, dpDscSinkCaps(caps));
  dpDscPps(dsc, pps);
  CHECK(dsc.slices == 4 && std::equal(std::begin(pps), std::end(pps), std::begin(uhd), std::end(uhd)));
  CHECK(dpDscConfig(3840, 2160, 594000, dpDscSinkCaps(caps)).slices == 2);   // 340 MHz each
  CHECK(!dpDscConfig(3840, 2160, 1400000, dpDscSinkCaps(caps)).slices && !dpDscConfig(3840, 2161, 594000, dpDscSinkCaps(caps)).slices);
  caps[1] = 0x11;
  caps[5] = 8;
  caps[6] = 0;
  dsc = dpDscConfig(5120, 2880, 967330, dpDscSinkCaps(caps));
  CHECK(dsc.slices == 4 && dsc.sliceHeight == 72 && dsc.lineBufDepth == 8 && !dsc.blockPred);
  dpDscPps(dsc, pps);
  CHECK(std::equal(std::begin(pps), std::end(pps), std::begin(wide), std::end(wide)));
  // Sinks leaving dpcd[11] (throughput) or dpcd[12] (max slice width) as 0 default to 340 MHz and 2560 px.
  {
    uint8_t defaulted[16]{1, 0x21, 0, 0, 0x0a, 0, 1, 0, 0, 1, 2, 0, 0};
    const auto defCaps = dpDscSinkCaps(defaulted);
    CHECK(defCaps.maxSliceWidth == 2560 && defCaps.sliceKhz == 0);
    const auto defCfg = dpDscConfig(5120, 2880, 967330, defCaps);
    CHECK(defCfg.slices == 4 && defCfg.sliceWidth == 1280 && defCfg.sliceHeight == 72);
    // SM8750 DPU 12.0 DSC 1.2a: 2-slice 600 MP/s sink uses DPU's 575 MHz per-slice cap (up to 1150 MHz across 2 slices)
    // and bounds sliceWidth by kMixerWidth (2560).
    uint8_t fast2Slice[16]{1, 0x21, 0, 0, 0x02, 0, 1, 0, 0, 1, 2, 6, 10}; // 600 MHz/slice, 3200 px sink maxSliceWidth
    const auto fastCaps = dpDscSinkCaps(fast2Slice);
    CHECK(fastCaps.sliceKhz == 600000 && fastCaps.maxSliceWidth == 3200);
    const auto uhd120 = dpDscConfig(3840, 2160, 1096800, fastCaps);
    CHECK(uhd120.slices == 2 && uhd120.sliceWidth == 1920 && uhd120.sliceHeight == 108);
    CHECK(dpDscConfig(3840, 2160, 1150000, fastCaps).slices == 2);
    CHECK(!dpDscConfig(3840, 2160, 1150001, fastCaps).slices);
    CHECK(dpDscConfig(5120, 2880, 967330, fastCaps).slices == 2);
    CHECK(!dpDscConfig(5124, 2880, 967330, fastCaps).slices); // 2562 > kMixerWidth (2560)
    // Clean integer slice heights across standard panel heights.
    CHECK(dpDscConfig(2560, 1440, 497750, fastCaps).sliceHeight == 72);
    CHECK(dpDscConfig(2560, 1600, 540000, fastCaps).sliceHeight == 40);
    CHECK(dpDscConfig(3840, 2560, 720000, fastCaps).sliceHeight == 40);
    CHECK(dpDscConfig(1920, 1080, 297000, fastCaps).sliceHeight == 108);
  }
  // A sink that does not say it: no DSC, a later version, no RGB, not at 8 bits, 170 MHz insufficient throughput, a line too wide.
  for (const auto &[at, value] : {std::array<uint8_t, 2>{0, 0}, {1, 0x31}, {9, 2}, {10, 4}, {11, 15}, {12, 3}}) {
    const uint8_t had = std::exchange(caps[at], value);
    CHECK(!dpDscConfig(5120, 2880, 967330, dpDscSinkCaps(caps)).slices);
    caps[at] = had;
  }
}

// Minimum link rate: the slowest rate that carries the mode comes first, then faster ones, then lower; lanes last.
static void testMinRate()
{
  const std::vector<StatusBytes> noLock(5, kCrPending);
  {
    Sink sink{{{kDpHbr2Khz, 4}, noLock}, {{kDpHbr3Khz, 4}, noLock}, {{kDpHbrKhz, 4}, noLock}, {{kDpRbrKhz, 4}, noLock},
              {{kDpHbr3Khz, 2}, noLock}, {{kDpHbr2Khz, 2}}};
    sink.caps[1] = 0x1e;   // the sink takes HBR3; the board's test cap allows it
    const auto result = trainDpLink(sink, 4, 533250, false, kDpHbr3Khz);
    CHECK(result.status == Train::Trained && result.attempts == 6 && result.link.rateKhz == kDpHbr2Khz && result.link.lanes == 2);
  }
  {
    // 1080p60 on four lanes needs only RBR.
    Sink sink{{{kDpRbrKhz, 4}}};
    sink.caps[1] = 0x1e;
    const auto result = trainDpLink(sink, 4, 148500, false, kDpHbr3Khz);
    CHECK(result.status == Train::Trained && result.attempts == 1 && result.link.rateKhz == kDpRbrKhz && result.link.lanes == 4);
    DpReceiverCaps parsed;
    CHECK(parseDpReceiverCaps(sink.caps.data(), sink.caps.size(), parsed));
    CHECK(dp_train_detail::bestDpLink(4, parsed, kDpHbr2Khz).rateKhz == kDpHbr2Khz);
  }
  {
    // Compression carries a stream at 8 bits per pixel with 2.4% for error correction.
    const DpLink two{kDpHbr2Khz, 2};
    CHECK(!dpCarries(two, 533250, false) && dpCarries(two, 533250, true));
    const uint64_t limit = uint64_t(2) * kDpHbr2Khz * 8 * 976 / 1000;
    CHECK(dpCarries(two, uint32_t(limit / 8), true) && !dpCarries(two, uint32_t(limit / 8 + 1), true));
  }
}

static void testTrainFallback()
{
  const std::vector<StatusBytes> noCr(5, kCrPending);
  const std::vector<StatusBytes> noEq(5, StatusBytes{0x33, 0x33, 1}); // symbol lock absent
  {
    Sink sink{{{kDpHbr2Khz, 4}, noCr}, {{kDpHbrKhz, 4}, noCr}, {{kDpRbrKhz, 4}}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.attempts == 3 && result.link.rateKhz == kDpRbrKhz);
    CHECK(sink.delays.size() == 12 && sink.disableWrites == 3);
  }
  {
    Sink sink{{{kDpHbr2Khz, 1}, {kCrOk}, noEq}, {{kDpHbrKhz, 1}}};
    const auto result = trainDpLink(sink, 1);
    CHECK(result.status == Train::Trained && result.attempts == 2 && result.link.rateKhz == kDpHbrKhz);
    CHECK(sink.delays.size() == 8 && sink.disableWrites == 2);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}, noCr}, {{kDpHbrKhz, 4}, noCr}, {{kDpRbrKhz, 4}, noCr},
              {{kDpHbr2Khz, 2}, noCr}, {{kDpHbrKhz, 2}}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.attempts == 5);
    CHECK(result.link.rateKhz == kDpHbrKhz && result.link.lanes == 2 && sink.delays.size() == 22);
    CHECK(sink.disableWrites == 5 && sink.current == Pattern::Disabled);
  }
  {
    Sink sink{};
    for (unsigned lanes : {4, 2, 1})
      for (uint32_t rate : {kDpHbr2Khz, kDpHbrKhz, kDpRbrKhz})
        sink.script.push_back({{rate, lanes}, noCr});
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::ClockRecoveryFailed && result.attempts == 9);
    CHECK(result.link.rateKhz == kDpRbrKhz && result.link.lanes == 1 && sink.delays.size() == 45);
    CHECK(sink.disableWrites == 9 && sink.current == Pattern::Disabled);
  }
  {
    Sink sink{};
    for (unsigned lanes : {4, 2, 1})
      for (uint32_t rate : {kDpHbr3Khz, kDpHbr2Khz, kDpHbrKhz, kDpRbrKhz})
        sink.script.push_back({{rate, lanes}, noCr});
    sink.script.back().cr = {kCrOk};
    sink.caps[1] = 0x1e;
    sink.caps[3] = 0x81;
    const auto result = trainDpLink(sink, 4, UINT32_MAX, false, kDpHbr3Khz);
    CHECK(result.status == Train::Trained && result.attempts == 12 && sink.disableWrites == 12);
    CHECK(result.link.rateKhz == kDpRbrKhz && result.link.lanes == 1 && sink.delays.size() == 57);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}, {kCrOk}, {{0x77, 0x07, 1}}}, {{kDpHbrKhz, 4}}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.attempts == 2 && result.link.rateKhz == kDpHbrKhz);
  }
  {
    Sink sink{{{kDpRbrKhz, 1}, {{0, 0, 0, 0, 0x0f}, kCrPending}}};
    sink.caps[1] = 0x06;
    CHECK(trainDpLink(sink, 1).status == Train::ClockRecoveryFailed);
    CHECK((sink.drives == std::vector<DpDrive>{{0, 0}, {3, 0}}));
    CHECK(sink.delays.size() == 2);
  }
  {
    std::vector<StatusBytes> oscillation;
    for (unsigned i = 0; i < 10; ++i) oscillation.push_back({0, 0, 0, 0, uint8_t((i + 1) % 2)});
    Sink sink{{{kDpRbrKhz, 1}, oscillation}};
    sink.caps[1] = 0x06;
    CHECK(trainDpLink(sink, 1).status == Train::ClockRecoveryFailed);
    CHECK(sink.delays.size() == 10 && sink.disableWrites == 1);
  }
  {
    const StatusBytes pre1{0, 0, 0, 0, 4}, pre2{0, 0, 0, 0, 8};
    Sink sink{{{kDpRbrKhz, 1}, {pre1, pre2, pre1, pre2, pre1}}};
    sink.caps[1] = 0x06;
    CHECK(trainDpLink(sink, 1).status == Train::ClockRecoveryFailed);
    CHECK(sink.delays.size() == 5 && sink.drives.size() == 5 && sink.disableWrites == 1);
  }
  {
    const StatusBytes swing1{0, 0, 0, 0, 1};
    Sink sink{{{kDpRbrKhz, 1}, {kCrPending, kCrPending, kCrPending, kCrPending, swing1, kCrOk}}};
    sink.caps[1] = 0x06;
    CHECK(trainDpLink(sink, 1).status == Train::Trained);
    CHECK((sink.drives == std::vector<DpDrive>{{0, 0}, {1, 0}}));
  }
}

static void testTrainErrors()
{
  DpReceiverCaps caps;
  std::array<uint8_t, 16> bytes{0x14, 0x14, 4};
  CHECK(parseDpReceiverCaps(bytes.data(), bytes.size(), caps));
  CHECK(caps.revision == 0x14 && caps.maxRateKhz == kDpHbr2Khz && caps.maxLanes == 4);
  CHECK(!parseDpReceiverCaps(nullptr, bytes.size(), caps));
  CHECK(!parseDpReceiverCaps(bytes.data(), 15, caps));
  for (const auto field : {0, 1, 2, 14}) {
    auto bad = bytes;
    bad[field] = 0xff;
    if (field == 0) bad[field] = 0;
    CHECK(!parseDpReceiverCaps(bad.data(), bad.size(), caps) && !caps.maxRateKhz);
  }
  {
    Sink sink{};
    CHECK(trainDpLink(sink, 3).status == Train::InvalidPinLanes && !sink.reads);
    sink.caps[2] = 3;
    CHECK(trainDpLink(sink, 4).status == Train::InvalidCaps && !sink.writes);
  }
  {
    Sink sink{};
    sink.faults = {{false, 0, Pattern::Disabled, Aux::Nack}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::AuxError && result.auxStatus == Aux::Nack && !result.attempts && !sink.writes);
  }
  // A sink that answers again is trained at the next rate; one that does not ends it.
  for (const auto &fault : {Fault{true, 0x100, Pattern::Disabled, Aux::Timeout},
                            Fault{true, 0x107, Pattern::Disabled, Aux::Nack},
                            Fault{true, 0x102, Pattern::Tps1, Aux::Nack},
                            Fault{false, 0x202, Pattern::Tps1, Aux::ShortTransfer},
                            Fault{false, 0x202, Pattern::Tps3, Aux::Timeout}}) {
    Sink sink{{{kDpHbr2Khz, 4}}, {{kDpHbrKhz, 4}}};
    sink.faults = {fault};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.attempts == 2 && result.link.rateKhz == kDpHbrKhz);
    CHECK(sink.current == Pattern::Disabled && sink.faults[0].used && sink.disableWrites == 2);

    Sink gone{{{kDpHbr2Khz, 4}}};
    gone.faults = {fault, {true, 0x102, fault.pattern, Aux::Timeout, 1}};
    const auto ended = trainDpLink(gone, 4);
    CHECK(ended.status == Train::AuxError && ended.auxStatus == fault.result && ended.attempts == 1);
    CHECK(gone.current == Pattern::Disabled && gone.disableWrites == 1);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}}};
    sink.faults = {{false, 0x202, Pattern::Tps1, Aux::Timeout}, {true, 0x102, Pattern::Tps1, Aux::Nack, 1}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::AuxError && result.auxStatus == Aux::Timeout);
    CHECK(sink.current == Pattern::Disabled && sink.disableWrites == 1 && sink.faults[1].used);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}}};
    sink.faults = {{true, 0x102, Pattern::Tps3, Aux::Nack, 1}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::AuxError && result.auxStatus == Aux::Nack);
    CHECK(sink.current == Pattern::Disabled && sink.disableWrites == 1 && sink.faults[0].used);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}}};
    sink.failPhy = true;
    CHECK(trainDpLink(sink, 4).status == Train::PhyError && !sink.writes);
  }
  for (const Pattern unplug : {Pattern::Tps1, Pattern::Tps3}) {
    Sink sink{{{kDpHbr2Khz, 4}}};
    sink.faults = {{false, 0x202, unplug, Aux::HpdLost}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::AuxError && result.auxStatus == Aux::HpdLost && result.attempts == 1);
    CHECK(sink.current == Pattern::Disabled && !sink.disableWrites && sink.faults[0].used);
  }
  struct UnplugDuringDelay : Sink {
    explicit UnplugDuringDelay(Pattern dropAt) : Sink{{{kDpHbr2Khz, 4}}}, dropAt(dropAt) {}
    Pattern dropAt;
    bool present = true;
    bool connected() const { return present; }
    void delayUs(unsigned delay)
    {
      Sink::delayUs(delay);
      if (current == dropAt) present = false;
    }
  };
  for (const Pattern unplug : {Pattern::Tps1, Pattern::Tps3}) {
    UnplugDuringDelay sink(unplug);
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::AuxError && result.auxStatus == Aux::HpdLost && result.attempts == 1);
    CHECK(sink.current == Pattern::Disabled && !sink.disableWrites);
    CHECK(sink.reads == (unplug == Pattern::Tps1 ? 1u : 2u));
  }
}

static void testReceiverCaps()
{
  DpReceiverCaps caps;
  constexpr uint8_t rates[] = {0x06, 0x0a, 0x14, 0x1e};
  constexpr uint32_t clocks[] = {162000, 270000, 540000, 810000};
  for (uint8_t revision : {0x11, 0x12, 0x13, 0x14}) {
    for (unsigned r = 0; r < std::size(rates); ++r) {
      for (uint8_t lanes : {1, 2, 4}) {
        std::array<uint8_t, 16> bytes{revision, rates[r], uint8_t(0xe0 | lanes), 0x81, 0, 0x15, 1, 0xcf};
        bytes[13] = 0x0f;
        bytes[14] = 4;
        CHECK(parseDpReceiverCaps(bytes.data(), bytes.size(), caps));
        CHECK(caps.revision == revision && caps.maxLanes == lanes && caps.maxRateKhz == clocks[r]);
        CHECK(caps.enhancedFraming && caps.downspread && caps.eqDelayUs == 16000);
        CHECK(caps.crDelayUs == (revision >= 0x14 ? 100u : 16000u));
        const Pattern eq = revision == 0x11 ? Pattern::Tps2 : revision < 0x14 ? Pattern::Tps3 : Pattern::Tps4;
        CHECK(caps.eqPattern == eq);
        CHECK(caps.hasSinkCount() && caps.downstream == DpDownstreamPort::Tmds &&
              caps.downstreamPorts == 15 && caps.detailedPortCaps);
        CHECK(caps.edpAlternateScrambler && caps.edpFramingChange && caps.edpDisplayControl && caps.edpMsaIgnored);
        bytes[5] &= ~1u;
        CHECK(parseDpReceiverCaps(bytes.data(), bytes.size(), caps));
        CHECK(!caps.hasSinkCount() && caps.downstream == DpDownstreamPort::None &&
              !caps.downstreamPorts && !caps.detailedPortCaps);
      }
    }
  }
  for (uint8_t lanes : {0, 3, 5, 8, 31}) {
    const std::array<uint8_t, 16> bytes{0x14, 0x14, lanes};
    CHECK(!parseDpReceiverCaps(bytes.data(), bytes.size(), caps) && !caps.revision && !caps.maxLanes);
  }
  for (uint8_t revision : {0x00, 0x0f, 0x1f, 0xff}) {
    const std::array<uint8_t, 16> bytes{revision, 0x14, 4};
    CHECK(!parseDpReceiverCaps(bytes.data(), bytes.size(), caps));
  }
  const std::array<uint8_t, 16> uhbrOnly{0x20, 0x14, 4, 0, 0, 0, 2};
  CHECK(!parseDpReceiverCaps(uhbrOnly.data(), uhbrOnly.size(), caps));

  Sink stale{{{kDpHbrKhz, 2}}};
  stale.caps[1] = 0x0a;
  stale.caps[14] = 0x80;
  stale.extendedCaps = {0x12, 0x06, 1};
  CHECK(trainDpLink(stale, 2).status == Train::Trained && stale.reads == 4);

  Sink malformed{};
  malformed.caps[14] = 0x80;
  malformed.extendedCaps = {0x14, 0x14, 0};
  CHECK(trainDpLink(malformed, 4).status == Train::InvalidCaps && malformed.reads == 2 && !malformed.writes);
  malformed.faults.push_back({false, 0x2200, Pattern::Disabled, Aux::ShortTransfer});
  const auto result = trainDpLink(malformed, 4);
  CHECK(result.status == Train::AuxError && result.auxStatus == Aux::ShortTransfer && !result.attempts && !malformed.writes);
}

// The words Linux's msm_dp_catalog_ctrl_config_msa and msm_dp_ctrl_calc_tu_parameters write for the same streams.
static void testStreamMath()
{
  const DpFraction uhd = dpPixelFraction(533250, 1350000), qhd = dpPixelFraction(241500, 1350000), whole = dpPixelFraction(675000, 675000);
  CHECK(uhd.m == 79 && uhd.n == 200 && qhd.m == 161 && qhd.n == 900 && whole.m == whole.n);
  const DpMvidNvid msa = dpMvidNvid(uhd, kDpHbr3Khz);
  CHECK(uint64_t(msa.m) * kDpHbr3Khz == uint64_t(533250) * msa.n);
  const DpTransferUnit wide = dpTransferUnit(533250, 3840, 160, kDpHbr3Khz, 2), one = dpTransferUnit(241500, 2560, 160, kDpHbr3Khz, 2);
  CHECK(wide.tu == 0x1f && wide.validBoundary == 0xc0020 && wide.validBoundary2 == 0x23003f);
  CHECK(one.tu == 0x23 && one.validBoundary == 0x260011 && one.validBoundary2 == 0x910021);
  // Qualcomm's _dp_panel_calc_tu, and a compressed line's transfer unit.
  const DpTransferUnit four = dpTransferUnit(1188000, 3840, 560, kDpHbr3Khz, 4, 4), two = dpTransferUnit(1188000, 3840, 560, kDpHbr3Khz, 2, 4);
  CHECK(four.tu == 0x34 && four.validBoundary == 0x2b0014 && four.validBoundary2 == 0);
  CHECK(two.tu == 0x21 && two.validBoundary == 0x15001a && two.validBoundary2 == 0x230033);
  // The PHY spreads its link clock down by 0.223 %: the pixel clock is programmed 0.2235 % up, so the stream runs at the
  // advertised rate (a 120.000 Hz mode had been measured at 119.732 Hz on HBR3).
  CHECK(dpSpreadKhz(0) == 0 && dpSpreadKhz(148500) == 148832 && dpSpreadKhz(533250) == 534442 && dpSpreadKhz(1188000) == 1190655);
  for (uint32_t pclk : {533250u, 241500u, 148500u, 1188000u}) {
    const DpFraction f = dpPixelFraction(dpSpreadKhz(pclk), 1350000);
    CHECK(f.m && f.n && f.m <= 0xffff && f.n <= 0xffff);
    const double real = 1350000.0 * f.m / f.n * (1.0 - 0.00223);
    CHECK(real > pclk * 0.99999 && real < pclk * 1.00001);
  }
}

static void testBandwidthMatrix()
{
  // Each mask is RBR/HBR/HBR2/HBR3 from low to high bit on 1, 2 and 4 lanes.
  constexpr struct {
    DpTiming timing;
    unsigned payload[3];
  } cases[] = {
    {k1080p60, {0xc, 0xe, 0xf}},
    {k1440p120, {0, 0x8, 0xc}},
    {k4k60Rb, {0, 0x8, 0xc}},
    {k4k60Cta, {0, 0, 0xc}},
  };
  constexpr uint32_t rates[] = {kDpRbrKhz, kDpHbrKhz, kDpHbr2Khz, kDpHbr3Khz};
  constexpr uint32_t payloadPerLane[] = {1296000, 2160000, 4320000, 6480000};
  for (unsigned l = 0; l < 3; ++l) {
    const unsigned lanes = 1u << l;
    for (unsigned r = 0; r < std::size(rates); ++r) {
      const DpLink link{rates[r], lanes};
      for (const auto &c : cases) CHECK(dpStreamFits(c.timing, link) == bool((c.payload[l] >> r) & 1));
      auto edge = k1080p60;
      edge.pixelKhz = lanes * payloadPerLane[r] / 24;
      CHECK(dpStreamFits(edge, link));
      ++edge.pixelKhz;
      CHECK(!dpStreamFits(edge, link));
    }
  }

  EdidInfo edid;
  edid.modeCount = 2;
  edid.modes[0].timing = k4k60Cta;
  edid.modes[1].timing = k1440p120;
  CHECK(preferredFittingMode(edid, {kDpHbr3Khz, 2}) == &edid.modes[1]);
  CHECK(!buildDpExternalModes(edid, {kDpHbr3Khz, 2}, DpPixelFormat::Rgb8, kDpHbr2Khz).count); // explicit sourceMaxRateKhz cap
  CHECK(buildDpExternalModes(edid, {kDpHbr3Khz, 2}, DpPixelFormat::Rgb8).count == 1); // HBR3 enabled on piano
  edid.modes[1].timing.interlaced = true;
  CHECK(!preferredFittingMode(edid, {kDpHbr3Khz, 2}));
}

static void testExternalModes()
{
  const auto wire = multiBlockEdid();
  EdidInfo edid;
  CHECK(parseEdid(wire.data(), wire.size(), edid) == Edid::Ok);
  constexpr DpLink wide{kDpHbr2Khz, 4}, narrow{kDpHbr2Khz, 2};
  constexpr auto rgb8 = DpPixelFormat::Rgb8;
  static_assert(DpExternalModes::kMaxModes == 32);
  CHECK(std::strcmp(dpModeRefusalName(DpModeRefusal::TableFull), "mode table full (kMaxModes = 32), not evaluated") == 0);
  const auto full = buildDpExternalModes(edid, wide, rgb8);
  CHECK(full.count == 6 && !full.timingId(6));
  for (size_t i = 0; i < full.count; ++i) {
    CHECK(full.timingId(i) && full.timingId(i) != kFirstExternalTimingId);
    for (size_t j = 0; j < i; ++j) CHECK(full.timingId(i) != full.timingId(j));
  }
  // The policy's default first, then the remaining fitting timings by descending pixel clock (higher refresh first at ties).
  CHECK(full.modes[0].pixelHz == 594000000 && full.modes[1].pixelHz == 533250000 &&
        full.modes[2].pixelHz == 297000000 && full.modes[2].horizontal.active == 1920 &&
        full.modes[3].pixelHz == 297000000 && full.modes[3].horizontal.active == 3840 &&
        full.modes[4].pixelHz == 241500000 && full.modes[5].pixelHz == 148500000);
  CHECK(full.nativeWidth == 3840 && full.nativeHeight == 2160 && full.nativeIndex == 1);
  CHECK((full.modes[5] == DpExternalTiming{{2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true},
                                          148500000, 60u << 16}));
  CHECK(full.modes[4].refresh16_16 == 3928919);  // 241.5 MHz / (2720 * 1481), rounded to 16.16
  const auto limited = buildDpExternalModes(edid, narrow, rgb8);
  CHECK(limited.count == 4 && limited.modes[0] == full.modes[4] && limited.modes[1] == full.modes[2] &&
        limited.modes[2] == full.modes[3] && limited.modes[3] == full.modes[5]);
  CHECK(limited.nativeWidth == 3840 && limited.nativeHeight == 2160);
  CHECK(limited.timingId(0) == full.timingId(4) && limited.timingId(1) == full.timingId(2) &&
        limited.timingId(2) == full.timingId(3) && limited.timingId(3) == full.timingId(5));
  const auto fallbackRate = buildDpExternalModes(edid, {kDpHbrKhz, 2}, rgb8);
  CHECK(fallbackRate.count == 1 && fallbackRate.modes[0] == full.modes[5] &&
        fallbackRate.timingId(0) == full.timingId(5));
  edid.preferredMode = 3;
  const auto reordered = buildDpExternalModes(edid, wide, rgb8);
  for (size_t i = 0; i < reordered.count; ++i)
    for (size_t j = 0; j < full.count; ++j)
      if (reordered.modes[i] == full.modes[j]) CHECK(reordered.timingId(i) == full.timingId(j));
  CHECK(!buildDpExternalModes(edid, {kDpRbrKhz, 1}, rgb8).count);
  CHECK(!buildDpExternalModes(edid, {kDpHbr2Khz, 3}, rgb8).count);
  for (auto format : {DpPixelFormat::Rgb10, DpPixelFormat::Ycbcr420, DpPixelFormat(255)})
    CHECK(!buildDpExternalModes(edid, wide, format).count);

  // Distinct EDID timings can share the same 29-bit hash, even with the same active raster.
  EdidInfo collision;
  collision.modeCount = 2;
  collision.modes[0].timing = {146829, 1920, 396, 111, 44, 1080, 45, 4, 5, true, true};
  collision.modes[1].timing = {227395, 1920, 294, 111, 44, 1080, 45, 4, 5, true, true};
  CHECK(dpTimingIdentity(collision.modes[0].timing).id() == dpTimingIdentity(collision.modes[1].timing).id());
  const auto sortedCollision = buildDpExternalModes(collision, narrow, rgb8);
  CHECK(sortedCollision.count == 2 && sortedCollision.timingId(0) != sortedCollision.timingId(1));
  std::swap(collision.modes[0], collision.modes[1]);
  collision.preferredMode = 1;
  const auto preferredCollision = buildDpExternalModes(collision, narrow, rgb8);
  CHECK(preferredCollision.count == 2 && preferredCollision.timingId(0) == sortedCollision.timingId(0) &&
        preferredCollision.timingId(1) == sortedCollision.timingId(1));

  // VICs can supply the first mode when every DTD falls outside the link budget.
  const auto base = baseBlock(k4k60Rb, 1);
  Block cta{2, 3, 9, 0, 0x44, 95, 105, 97, 16};
  seal(cta.data());
  const auto fallback = wireEdid({base, cta});
  CHECK(parseEdid(fallback.data(), fallback.size(), edid) == Edid::Ok);
  const auto ctaModes = buildDpExternalModes(edid, narrow, rgb8);
  CHECK(ctaModes.count == 2 && ctaModes.modes[0] == full.modes[5] && ctaModes.modes[1] == full.modes[3]);

  edid = {};
  edid.modeCount = 1;
  DpTiming &t = edid.modes[0].timing;
  t = k4k30;
  t.pixelKhz = 360000;   // two HBR2 lanes carry 8.64 Gbit/s
  CHECK(buildDpExternalModes(edid, narrow, rgb8).count == 1);
  ++t.pixelKhz;
  CHECK(!buildDpExternalModes(edid, narrow, rgb8).count);
  t = k4k60Cta;
  ++t.pixelKhz;
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);
  t = {1045229, 3840, 80, 8, 32, 2160, 62, 48, 8, true, false}; // 3840x2160 at 120 Hz, CVT-RB2
  CHECK(edidModeFits(t, {kDpHbr3Khz, 4}) && buildDpExternalModes(edid, {kDpHbr3Khz, 4}, rgb8, kDpHbr3Khz).count == 1);
  // Two pixels per INTF clock: the half clock ends at 675 MHz.
  EdidMode pixelMode{};
  pixelMode.timing = {1350000, 1280, 370, 100, 50, 720, 30, 10, 5, true, true};
  DpExternalTiming carried{};
  CHECK(dpCarried(pixelMode, {kDpHbr3Khz, 4}, true, carried) && carried.pixelHz == 1350000000 && carried.dsc);
  pixelMode.timing.pixelKhz += 2;
  CHECK(!dpCarried(pixelMode, {kDpHbr3Khz, 4}, true, carried));
  t = k1440p120;
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);
  t = {586586, 2560, 160, 48, 32, 1440, 83, 3, 5, true, false};   // 1440p at 144 Hz: two mixers
  const auto fast = buildDpExternalModes(edid, wide, rgb8);
  CHECK(fast.count == 1 && fast.modes[0].refresh16_16 >> 16 >= 141);
  t = {580000, 5120, 160, 48, 32, 1440, 41, 3, 5, true, false};
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);
  t.hActive = 5122;   // two mixers are 5120 wide
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);

  t = k1080p60;
  t.pixelKhz = 0;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t = k1080p60;
  t.hSyncWidth = 0;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t.hSyncWidth = t.hBlank;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t = k1080p60;
  t.vBlank = UINT16_MAX;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t = k1080p60;
  t.interlaced = true;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t.interlaced = false;
  t.separateSync = false;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t = k1080p60;
  ++t.hActive;
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);
  t = {556750, 4096, 80, 8, 32, 2160, 62, 48, 8, true, false}; // 4096x2160 at 60 Hz, CVT-RB2
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);

  t = {9600, 640, 160, 16, 96, 480, 20, 2, 2}; // 800 * 500 pixels per frame
  CHECK(buildDpExternalModes(edid, wide, rgb8).modes[0].refresh16_16 == (24u << 16));
  t.pixelKhz = 8000;
  CHECK(buildDpExternalModes(edid, wide, rgb8).modes[0].refresh16_16 == (20u << 16));
  t.pixelKhz = 96000;
  CHECK(buildDpExternalModes(edid, wide, rgb8).modes[0].refresh16_16 == (240u << 16));
  t = {300000, 1, 1, 0, 1, 1, 1, 0, 1}; // four pixels a frame: no 16.16 refresh
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);

  edid.modeCount = EdidInfo::kMaxModes;
  for (size_t i = 0; i < edid.modeCount; ++i) {
    edid.modes[i].timing = k1080p60;
    edid.modes[i].timing.pixelKhz += uint32_t(i / 2);
    edid.modes[i].timing.vSyncPositive = (i & 1) != 0;
  }
  const auto capped = buildDpExternalModes(edid, wide, rgb8);
  CHECK(capped.count == DpExternalModes::kMaxModes && !capped.timingId(capped.count));
  // Descending pixel clock; equal clocks keep EDID order (detailed timings before VICs, then index ascending).
  size_t at = 0;
  for (size_t pair = EdidInfo::kMaxModes / 2 - 1; at < capped.count; --pair) {
    for (const size_t source : {2 * pair, 2 * pair + 1}) {
      if (at >= capped.count) break;
      CHECK(capped.modes[at].pixelHz == edid.modes[source].timing.pixelKhz * 1000);
      CHECK(capped.modes[at].vertical.positiveSync == edid.modes[source].timing.vSyncPositive);
      ++at;
    }
  }
  CHECK(at == capped.count);
  ++edid.modeCount;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
}

static void testCtaModesOnTrainedLink()
{
  const auto base = baseBlock(k1080p60, 2);
  // 4K60 (16:9 and 64:27), 8K60, and a 4:2:0-only 4K30 code.
  Block cta{2, 3, 11, 0, 0x43, 97, 107, 199, 0xe2, 0x0e, 95};
  seal(cta.data());
  auto displayId = displayIdTimingBlock(true);
  // Advertise the 8K60 raster as a Type VII timing, with its 2376 MHz clock.
  constexpr unsigned clock = 2376000 - 1;
  displayId[8] = uint8_t(clock);
  displayId[9] = uint8_t(clock >> 8);
  displayId[10] = uint8_t(clock >> 16);
  const uint8_t raster[] = {0xff, 0x1d, 0x2f, 0x02, 71, 0x80, 175, 0,
                            0xdf, 0x10, 179, 0, 15, 0x80, 19, 0};
  std::copy(std::begin(raster), std::end(raster), displayId.begin() + 12);
  sealDisplayId(displayId);
  auto wire = wireEdid({base, cta, displayId});
  EdidInfo edid;
  CHECK(parseEdid(wire.data(), wire.size(), edid) == Edid::Ok);
  CHECK(edid.modeCount == 4 && edid.hasVic(97) && edid.hasVic(107) && edid.hasVic(199) && !edid.hasVic(95));
  CHECK(edid.modes[3].timing.hActive == 7680 && edid.modes[3].timing.vActive == 4320);
  CHECK(!edidModeFits(edid.modes[3].timing, {kDpHbr3Khz, 4}));
  auto overflow = k4k60Cta;
  overflow.pixelKhz = UINT32_MAX;
  CHECK(!dpStreamFits(overflow, {kDpHbr3Khz, 4}));

  for (const DpLink link : {DpLink{kDpHbr2Khz, 4}, {kDpHbr3Khz, 4}, {kDpHbrKhz, 2}, {kDpHbr3Khz, 2}}) {
    Sink sink{{link}};
    sink.caps[1] = uint8_t(link.rateKhz / 27000);
    sink.caps[3] = 0x80; // supports TPS4
    const auto trained = trainDpLink(sink, link.lanes, UINT32_MAX, false, link.rateKhz);
    CHECK(trained.status == Train::Trained && trained.link.rateKhz == link.rateKhz && trained.link.lanes == link.lanes);
    const auto modes = buildDpExternalModes(edid, trained.link, DpPixelFormat::Rgb8, link.rateKhz);
    CHECK(modes.count == (link.lanes == 4 ? 2u : 1u));
    CHECK(modes.modes[(link.lanes == 4 ? 1 : 0)].pixelHz == 148500000 &&
          modes.modes[(link.lanes == 4 ? 1 : 0)].refresh16_16 == (60u << 16));
    if (link.lanes == 4)
      CHECK(modes.modes[0].pixelHz == 594000000 && modes.modes[0].refresh16_16 == (60u << 16));
  }

  wire[kEdidBlockBytes + 127] ^= 1;
  CHECK(parseEdid(wire.data(), wire.size(), edid) == Edid::Ok && !edid.hasVic(97));
  cta[10] = 128;
  seal(cta.data());
  wire = wireEdid({base, cta, displayId});
  CHECK(parseEdid(wire.data(), wire.size(), edid) == Edid::Ok && edid.modeCount && !edid.hasVic(128));
}

struct HotplugSink : Sink {
  using Sink::Sink;
  std::vector<uint8_t> edid;
  std::vector<Aux> edidReplies;
  size_t nextReply = 0, nextOffset = 0;
  unsigned edidReads = 0, countReads = 0, irqReads = 0, starts = 0, teardowns = 0;
  uint8_t sinkCount = 1, irqVector = 0;
  StatusBytes irqStatus = kEqOk;
  Aux irqReply = Aux::Ack, countReply = Aux::Ack;
  DpExternalTiming runningMode{};
  sm8750dp::DpDscConfig lastDsc{};
  bool auxOpen = false, phyOn = false, streamOn = false, failStream = false, failCompress = false, compressed = false;

  Aux readEdid(size_t offset, uint8_t *bytes, size_t size)
  {
    ++edidReads;
    CHECK(auxOpen && !phyOn && !streamOn && offset == nextOffset && size == kDpEdidAuxChunk);
    if (nextReply < edidReplies.size()) {
      const Aux reply = edidReplies[nextReply++];
      if (reply != Aux::Ack) return reply;
    }
    if (offset > edid.size() || size > edid.size() - offset) return Aux::ShortTransfer;
    std::copy_n(edid.data() + offset, size, bytes);
    nextOffset += size;
    return Aux::Ack;
  }

  Aux auxRead(uint32_t addr, uint8_t *bytes, size_t size)
  {
    if (addr == 0) {
      CHECK(!auxOpen && !nextOffset && !streamOn);
      auxOpen = true;
    }
    CHECK(auxOpen);
    if (streamOn && addr == 0x200 && size == 8) {
      ++irqReads;
      if (irqReply == Aux::Ack) {
        bytes[0] = sinkCount;
        bytes[1] = irqVector;
        std::copy(irqStatus.begin(), irqStatus.end(), bytes + 2);
      }
      return irqReply;
    }
    if (!streamOn && addr == 0x200 && size == 1) {
      ++countReads;
      if (countReply == Aux::Ack) bytes[0] = sinkCount;
      return countReply;
    }
    if (addr == 0x202) CHECK(nextOffset == edid.size() || nextOffset == 0);   // 0: cached EDID on the same plug
    return Sink::auxRead(addr, bytes, size);
  }

  bool setPhy(uint32_t rate, unsigned lanes, unsigned swing, unsigned pre)
  {
    phyOn = true;
    return Sink::setPhy(rate, lanes, swing, pre);
  }

  bool compress(const sm8750dp::DpDscConfig &config)
  {
    compressed = true;
    lastDsc = config;
    return !failCompress;
  }

  bool startStream(DpLink link, const DpExternalTiming &mode)
  {
    CHECK(phyOn && !streamOn && current == Pattern::Disabled && mode.pixelHz);
    CHECK(attempt && attempt <= script.size() && script[attempt - 1].link.rateKhz == link.rateKhz &&
          script[attempt - 1].link.lanes == link.lanes);
    CHECK(mode.dsc == (lastDsc.slices != 0));
    ++starts;
    streamOn = true;
    runningMode = mode;
    return !failStream;
  }

  void teardown()
  {
    CHECK(auxOpen && current == Pattern::Disabled);
    ++teardowns;
    streamOn = phyOn = auxOpen = compressed = false;
    runningMode = {};
    lastDsc = {};
    compressed = false;
    nextOffset = 0;
  }
};

using Hotplug = DpHotplugStatus;

static void checkParked(const DpHotplug &port, const HotplugSink &sink)
{
  CHECK(port.status() != Hotplug::Active);
  CHECK(!port.link().rateKhz && !port.link().lanes && !port.modes().count && !port.modes().timingId(0));
  for (const auto &mode : port.modes().modes) CHECK(mode == DpExternalTiming{});
  CHECK(sink.runningMode == DpExternalTiming{});
  CHECK(!sink.auxOpen && !sink.phyOn && !sink.streamOn && !sink.nextOffset && sink.current == Pattern::Disabled);
}

static void testHotplug()
{
  DpHotplug port;
  const std::vector<StatusBytes> noLock(5, kCrPending);
  HotplugSink sink{{{kDpHbr2Khz, 4}, noLock}, {{kDpHbrKhz, 4}, noLock}, {{kDpRbrKhz, 4}, noLock},
                   {{kDpHbr2Khz, 2}}, {{kDpRbrKhz, 4}}, {{kDpHbr2Khz, 2}}};
  checkParked(port, sink);
  CHECK(port.hpd(sink, false, true, 4) == Hotplug::Disconnected);
  CHECK(port.hpd(sink, true, false, 3) == Hotplug::InvalidPinLanes);
  CHECK(!sink.edidReads && !sink.reads && !sink.writes && !sink.teardowns);

  sink.edid = multiBlockEdid();
  sink.edidReplies = {Aux::Ack, Aux::Defer, Aux::Timeout};
  CHECK(port.hpd(sink, true, false, 4) == Hotplug::Active);
  CHECK(sink.attempt == 4 && sink.starts == 1 && sink.streamOn && sink.edidReads == 34);
  CHECK(sink.delays.size() >= 2 && sink.delays[0] == kDpEdidAuxRetryDelayUs && sink.delays[1] == kDpEdidAuxRetryDelayUs);
  CHECK(port.link().rateKhz == kDpHbr2Khz && port.link().lanes == 2);
  CHECK(port.modes().count == 4 && port.modes().modes[0].pixelHz == 241500000); // preferred: 1440p60, then 1080p100, 4K30, 1080p60
  CHECK(sink.runningMode == port.modes().modes[0]);
  CHECK(port.hpd(sink, true, false, 4) == Hotplug::Active);
  CHECK(sink.edidReads == 34 && !sink.irqReads && !sink.teardowns);
  sink.irqStatus = {0x77, 0, 1};  // the other two lanes are inactive after fallback
  sink.sinkCount = 0; // direct sinks need not report a count
  sink.irqVector = 4; // CP_IRQ is diagnostic and does not trigger training
  CHECK(port.hpd(sink, true, true, 4) == Hotplug::Active);
  CHECK(sink.irqReads == 1 && sink.starts == 1 && !sink.teardowns);
  CHECK(port.lastIrq().linkHealthy && port.lastIrq().serviceVector == 4 && !sink.countReads);

  sink.irqStatus = {0x17, 0, 1};  // second active lane lost equalization
  sink.edid = wireEdid({baseBlock(k1080p60)});
  CHECK(port.hpd(sink, true, true, 4) == Hotplug::Active);
  CHECK(sink.irqReads == 2 && sink.teardowns == 1 && sink.starts == 2 && port.link().lanes == 4);
  CHECK(port.modes().count == 1 && port.modes().modes[0].pixelHz == 148500000 && !port.modes().modes[1].pixelHz);

  sink.edid = wireEdid({baseBlock(k4k30)});
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::Active);
  CHECK(port.link().lanes == 2 && port.modes().count == 1 && port.modes().modes[0].pixelHz == 297000000);
  CHECK(port.hpd(sink, false, true, 2) == Hotplug::Disconnected && sink.teardowns == 3);
  CHECK(!port.lastIrq().serviceVector && !port.lastIrq().linkHealthy);
  checkParked(port, sink);
  CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected && sink.teardowns == 3);

  for (unsigned cycle = 0; cycle < 6; ++cycle) {
    const DpTiming &mode = cycle & 1 ? k1440p60 : k1080p60;
    sink.edid = wireEdid({baseBlock(mode)});
    sink.script.push_back({{cycle & 1 ? kDpHbr2Khz : kDpHbrKhz, 2}});   // no faster than the mode needs
    CHECK(port.hpd(sink, true, false, 2) == Hotplug::Active);
    CHECK(port.modes().count == 1 && port.modes().modes[0].pixelHz == mode.pixelKhz * 1000);
    CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected);
    checkParked(port, sink);
  }
  CHECK(sink.starts == 9 && sink.teardowns == 9 && sink.attempt == sink.script.size());
}

static void testHotplugErrors()
{
  DpHotplug port;
  for (Aux reply : {Aux::Nack, Aux::ShortTransfer, Aux::IoError, Aux::Defer, Aux::Timeout}) {
    HotplugSink sink({});
    sink.edid = wireEdid({baseBlock(k1080p60)});
    sink.edidReplies.assign(kDpEdidAuxAttempts, reply);
    const unsigned attempts = reply == Aux::IoError ? 1 : kDpEdidAuxAttempts;
    CHECK(port.hpd(sink, true, false, 4) == Hotplug::EdidAuxError);
    CHECK(sink.edidReads == attempts && sink.delays.size() == attempts - 1 && sink.reads == 1 &&
          !sink.starts && sink.teardowns == 1);
    checkParked(port, sink);
    CHECK(port.hpd(sink, true, false, 4) == Hotplug::EdidAuxError && sink.edidReads == attempts);
    CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected && sink.teardowns == 1);
  }

  HotplugSink sink{{{kDpHbrKhz, 2}}, {{kDpHbrKhz, 2}}, {{kDpHbrKhz, 2}}};
  sink.edid = wireEdid({baseBlock(k1080p60, kEdidMaxBlocks)});
  sink.edid[0] = 1;
  seal(sink.edid.data());
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::BadEdid);
  CHECK(sink.edidReads == 8 && sink.reads == 1);
  checkParked(port, sink);
  sink.edid = wireEdid({baseBlock(k1080p60)});
  sink.edid[126] = 1; // corrupt the checksum and make the extension count plausible
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::BadEdid && sink.edidReads == 16 && sink.reads == 2);
  checkParked(port, sink);

  sink.edid = wireEdid({baseBlock(k1440p120)});
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::NoMode && !sink.starts && !sink.attempt);
  checkParked(port, sink);
  sink.edid = wireEdid({baseBlock(k1080p60)});
  sink.failStream = true;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::StreamFailed && sink.starts == 1);
  checkParked(port, sink);
  sink.failStream = false;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active && sink.starts == 2);

  // An unreadable IRQ status invalidates the active stream and tries one fresh training session.
  sink.irqReply = Aux::Timeout;
  sink.faults.push_back({false, 0, Pattern::Disabled, Aux::Nack});
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::TrainFailed && sink.irqReads == 1 && sink.faults[0].used);
  checkParked(port, sink);
  CHECK(port.hpd(sink, false, true, 0) == Hotplug::Disconnected && sink.teardowns == 6);
}

static void testHpdIrq()
{
  std::array<uint8_t, 8> bytes{0xc1, 0xff, 0x77, 0x07, 0xc1, 0, 0xff, 0xff};
  DpHpdIrq irq;
  CHECK(parseDpHpdIrq(bytes.data(), bytes.size(), 0x11, 2, irq));
  CHECK(irq.sinkCount == 1 && irq.serviceVector == 0x4f && irq.contentProtectionReady &&
        irq.downstreamChanged && irq.linkStatusUpdated && irq.linkHealthy &&
        irq.clockRecoveryOk && irq.channelEqualizationOk && irq.symbolLocked && irq.alignOk);
  CHECK(parseDpHpdIrq(bytes.data(), bytes.size(), 0x12, 4, irq));
  CHECK(irq.sinkCount == 65 && irq.serviceVector == 0x7f && !irq.linkHealthy &&
        !irq.clockRecoveryOk && !irq.channelEqualizationOk && !irq.symbolLocked && irq.alignOk);
  bytes[2] = 0x70; // lane 0 loses clock recovery (and EQ/symbol lock)
  CHECK(parseDpHpdIrq(bytes.data(), bytes.size(), 0x12, 2, irq) && !irq.clockRecoveryOk && !irq.linkHealthy);
  bytes[2] = 0x77;
  bytes[4] = 0xc0; // alignment lost, downstream flag still set
  CHECK(parseDpHpdIrq(bytes.data(), bytes.size(), 0x12, 2, irq) && !irq.alignOk && !irq.linkHealthy);
  CHECK(!parseDpHpdIrq(bytes.data(), bytes.size(), 0x14, 0, irq));
  CHECK(!irq.serviceVector && !irq.sinkCount && !irq.linkHealthy);
  CHECK(!parseDpHpdIrq(nullptr, bytes.size(), 0x14, 4, irq));
  for (size_t length = 0; length < bytes.size(); ++length) {
    const std::vector<uint8_t> shortStatus(bytes.begin(), bytes.begin() + length);
    CHECK(!parseDpHpdIrq(shortStatus.data(), shortStatus.size(), 0x14, 4, irq));
  }
  CHECK(dpSinkCount(0xff, 0x14) == 127 && dpSinkCount(0x40, 0x14) == 0);
}

static void testBranchHotplug()
{
  DpHotplug port;
  HotplugSink sink{{{kDpHbrKhz, 2}}, {{kDpHbrKhz, 2}}, {{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 2}}};
  sink.caps[5] = 0x15; // TMDS branch, detailed port caps
  sink.caps[7] = 2;
  sink.sinkCount = 0x40; // CP_READY alone means zero sinks
  sink.edid = wireEdid({baseBlock(k1080p60)});
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::NoSink);
  CHECK(sink.countReads == 1 && !sink.edidReads && !sink.starts && sink.teardowns == 1);
  checkParked(port, sink);
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::NoSink && sink.countReads == 1);

  sink.sinkCount = 0x81; // 65 reported, still one SST stream
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(sink.countReads == 2 && sink.starts == 1 && sink.edidReads == 8);
  sink.sinkCount = 1;

  sink.irqVector = 0x22; // service requests do not change the host SST policy
  sink.irqStatus[2] = 0x81; // LINK_STATUS_UPDATED while the link is healthy
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(port.lastIrq().serviceVector == 0x22 && port.lastIrq().linkStatusUpdated);
  CHECK(sink.starts == 1 && sink.teardowns == 1);
  sink.irqStatus[2] = 0; // both lanes still equalized but alignment lost
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(sink.starts == 2 && sink.teardowns == 2 && sink.countReads == 3);

  sink.irqStatus[2] = 0x41; // downstream changed even though count and link are stable
  sink.edid = wireEdid({baseBlock(k1440p60)});
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(port.lastIrq().downstreamChanged && port.lastIrq().linkHealthy);
  CHECK(sink.starts == 3 && sink.teardowns == 3 && sink.countReads == 4);
  CHECK(port.modes().count == 1 && port.modes().modes[0].pixelHz == 241500000);

  sink.sinkCount = 0;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::NoSink);
  CHECK(sink.starts == 3 && sink.teardowns == 4 && sink.countReads == 4 && sink.edidReads == 24);
  checkParked(port, sink);
  CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected && sink.teardowns == 4);

  sink.countReply = Aux::ShortTransfer;
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::TrainFailed);
  CHECK(sink.edidReads == 24 && sink.teardowns == 5);
  checkParked(port, sink);
  sink.countReply = Aux::Ack;
  sink.sinkCount = 1;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(sink.starts == 4 && sink.irqReads == 4 && sink.countReads == 6);
  CHECK(port.hpd(sink, false, true, 0) == Hotplug::Disconnected && sink.teardowns == 6);
  checkParked(port, sink);
}

static void testCompressedModes()
{
  Block block{0x70, 0x12, 23, 3, 0, 3, 1, 20, 0xdc, 0x79, 1, 0x84, 0xff, 19, 103, 1, 23, 128, 95, 0,
              63, 11, 61, 0, 47, 0, 7, 0};
  sealDisplayId(block);
  Block cta{2, 3, 6, 0, 0x41, 97};
  seal(cta.data());
  const auto wire = wireEdid({baseBlock(k4k60Rb, 2), cta, block});
  EdidInfo edid;
  CHECK(parseEdid(wire.data(), wire.size(), edid) == Edid::Ok && edid.modeCount == 3);
  constexpr auto rgb8 = DpPixelFormat::Rgb8;
  // 5K at 60 Hz fits four HBR3 lanes at two pixels a clock and is the policy's default there.
  const auto all = buildDpExternalModes(edid, {kDpHbr3Khz, 4}, rgb8, kDpHbr3Khz);
  CHECK(all.count == 3 && all.modes[0].pixelHz == 967330000 && all.modes[0].horizontal.active == 5120 &&
        ((all.modes[0].refresh16_16 + 32768) >> 16) == 60 && !all.modes[0].dsc);
  // Two HBR3 lanes carry 4K60 CVT-RB uncompressed, while DisplayID advertises true native 5120x2880@60:
  // addCompressedModes promotes native 5K@60Hz DSC to modes[0] and keeps 4K60 uncompressed and 4K60 CTA DSC after it.
  auto modes = buildDpExternalModes(edid, {kDpHbr3Khz, 2}, rgb8, kDpHbr3Khz);
  CHECK(modes.count == 1 && modes.modes[0].pixelHz == 533250000 && !modes.modes[0].dsc &&
        modes.nativeWidth == 5120 && modes.nativeHeight == 2880);
  const uint8_t dscCaps[16]{1, 0x21, 0, 0, 0x0a, 0, 1, 0, 0, 1, 2, 1, 8};
  addCompressedModes(modes, edid, {kDpHbr3Khz, 2}, dpDscSinkCaps(dscCaps));
  CHECK(modes.count == 3 && modes.preferred == 0 && modes.nativeIndex == 0);
  CHECK(modes.modes[0].horizontal.active == 5120 && modes.modes[0].dsc && modes.modes[0].pixelHz == 967330000);
  CHECK(modes.modes[1].pixelHz == 533250000 && !modes.modes[1].dsc);
  CHECK(modes.modes[2].pixelHz == 594000000 && modes.modes[2].dsc);
  for (size_t i = 0; i < modes.count; ++i) {
    CHECK(modes.timingId(i) && modes.timingId(i) != kFirstExternalTimingId);
    for (size_t j = 0; j < i; ++j) CHECK(modes.timingId(i) != modes.timingId(j));
  }
  // (a) HBR3 2-lane carries 4K60 CVT-RB uncompressed as modes[0].
  {
    const auto edid4kWire = wireEdid({baseBlock(k4k60Rb)});
    EdidInfo edid4k;
    CHECK(parseEdid(edid4kWire.data(), edid4kWire.size(), edid4k) == Edid::Ok);
    const auto hbr3_2 = buildDpExternalModes(edid4k, {kDpHbr3Khz, 2}, rgb8);
    CHECK(hbr3_2.count == 1 && !hbr3_2.modes[0].dsc && hbr3_2.modes[0].horizontal.active == 3840 &&
          hbr3_2.modes[0].vertical.active == 2160 && hbr3_2.modes[0].pixelHz == 533250000);
  }
  // (b) HBR2 2-lane + DSC sink promotes 3840x2160@60 DSC over 2560x1440@60 uncompressed to modes[0],
  // (d) non-DSC 4K monitor lacking VIC 95 gets 3840x2160@30 appended, and
  // (e) 4-lane link fitting native uncompressed leaves modes[0] uncompressed.
  {
    auto base = baseBlock(k4k60Rb);
    putDtd(base, 72, k1440p60);
    seal(base.data());
    const auto wire4k = wireEdid({base});
    EdidInfo edid4k;
    CHECK(parseEdid(wire4k.data(), wire4k.size(), edid4k) == Edid::Ok);
    auto m2 = buildDpExternalModes(edid4k, {kDpHbr2Khz, 2}, rgb8);
    CHECK(m2.count == 1 && m2.modes[0].horizontal.active == 2560 && !m2.modes[0].dsc);
    addCompressedModes(m2, edid4k, {kDpHbr2Khz, 2}, dpDscSinkCaps(dscCaps));
    CHECK(m2.count == 2 && m2.preferred == 0 && m2.nativeIndex == 0);
    CHECK(m2.modes[0].dsc && m2.modes[0].horizontal.active == 3840 && m2.modes[0].vertical.active == 2160 &&
          m2.modes[0].pixelHz == 533250000);
    CHECK(!m2.modes[1].dsc && m2.modes[1].horizontal.active == 2560 && m2.modes[1].vertical.active == 1440);
    CHECK(m2.timingId(0) != m2.timingId(1));

    // (b') High-refresh 4K120 + 4K60 in CTA: prefers 50..65 Hz (4K60) for reliable initial training.
    Block cta4k{2, 3, 7, 0, 0x42, 97, 118};
    seal(cta4k.data());
    auto baseHi = baseBlock(k4k60Cta, 1);
    putDtd(baseHi, 72, k1440p60);
    seal(baseHi.data());
    const auto wireHi = wireEdid({baseHi, cta4k});
    EdidInfo edidHi;
    CHECK(parseEdid(wireHi.data(), wireHi.size(), edidHi) == Edid::Ok);
    auto mHi = buildDpExternalModes(edidHi, {kDpHbr2Khz, 2}, rgb8);
    CHECK(mHi.count == 1 && mHi.modes[0].horizontal.active == 2560 && !mHi.modes[0].dsc);
    addCompressedModes(mHi, edidHi, {kDpHbr2Khz, 2}, dpDscSinkCaps(dscCaps));
    CHECK(mHi.count >= 2 && mHi.preferred == 0 && mHi.nativeIndex == 0);
    CHECK(mHi.modes[0].dsc && mHi.modes[0].horizontal.active == 3840 && mHi.modes[0].pixelHz == 594000000);

    // (d) Non-DSC HBR2 2-lane 4K monitor lacking VIC 95 gets 3840x2160@30 appended.
    auto mNoDsc = buildDpExternalModes(edid4k, {kDpHbr2Khz, 2}, rgb8);
    CHECK(mNoDsc.count == 1 && mNoDsc.modes[0].horizontal.active == 2560);
    addFallback4k30Mode(mNoDsc, edid4k, {kDpHbr2Khz, 2});
    CHECK(mNoDsc.count == 2 && mNoDsc.modes[1].horizontal.active == 3840 && mNoDsc.modes[1].vertical.active == 2160 &&
          !mNoDsc.modes[1].dsc && mNoDsc.modes[1].pixelHz == 297000000 && mNoDsc.timingId(1) != 0);
    addFallback4k30Mode(mNoDsc, edid4k, {kDpHbr2Khz, 2});
    CHECK(mNoDsc.count == 2);   // idempotent once a 3840x2160 mode exists

    // (e) 4-lane link fitting native uncompressed leaves modes[0] uncompressed even when DSC modes are added.
    auto m4 = buildDpExternalModes(edid4k, {kDpHbr2Khz, 4}, rgb8);
    addCompressedModes(m4, edid4k, {kDpHbr2Khz, 4}, dpDscSinkCaps(dscCaps));
    CHECK(m4.count >= 1 && m4.preferred == 0 && !m4.modes[0].dsc &&
          m4.modes[0].horizontal.active == 3840 && m4.modes[0].vertical.active == 2160);
  }
}

static void testCachedEdidModeSwitch()
{
  auto base = baseBlock(k1080p60);
  putDtd(base, 72, k1440p60);
  seal(base.data());
  // Preferred DTD 1080p60; the policy's default is the larger 1440p60 (at least 50 Hz).
  const DpExternalTiming hd{{2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true}, 148500000, 60u << 16};
  const DpExternalTiming qhd{{2720, 2560, 32, 80, 48, true}, {1481, 1440, 5, 33, 3, false}, 241500000, 3928919};
  DpHotplug port;
  HotplugSink sink{{{kDpHbrKhz, 4}}, {{kDpRbrKhz, 4}}, {{kDpHbrKhz, 4}}};
  sink.edid = wireEdid({base});
  CHECK(port.hpd(sink, true, false, 4) == Hotplug::Active);
  CHECK(sink.edidReads == 8 && sink.starts == 1 && port.modes().preferred == 0 && sink.runningMode == qhd);
  // Choosing another mode on the same plug keeps the EDID, also when the dock pulses HPD with the change.
  port.choose(hd);
  CHECK(port.hpd(sink, true, true, 4) == Hotplug::Active);
  CHECK(sink.edidReads == 8 && sink.teardowns == 1 && sink.starts == 2 && sink.runningMode == hd);
  CHECK(port.link().rateKhz == kDpRbrKhz && port.link().lanes == 4);
  // A new plug reads it again and forgets the chosen mode.
  CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected);
  CHECK(port.hpd(sink, true, false, 4) == Hotplug::Active);
  CHECK(sink.edidReads == 16 && sink.starts == 3 && sink.runningMode == qhd);
}

static void testQmpTables()
{
  static_assert(piano_dp_qmp_piano_max_mbps * 100 == kDpHbr2Khz);
  // c23b2ad1: the 3 nm PLL's PLL_IVCO (0x00f4) is the vendor driver's 0x07, not Linux's 4 nm 0x0f.
  {
    uint32_t ivco = 0;
    for (const auto &w : piano_dp_qmp_serdes_common)
      if (w.offset == 0x00f4) ivco = w.value;
    CHECK(ivco == 0x07);
  }
  const struct {
    uint32_t rateKhz;
    const PianoDpQmpWrite *overlay;
    const uint8_t (&swing)[4][4], (&pre)[4][4];
  } supported[] = {
    {kDpRbrKhz, piano_dp_qmp_serdes_rbr, piano_dp_qmp_swing_hbr_rbr, piano_dp_qmp_pre_emphasis_hbr_rbr},
    {kDpHbrKhz, piano_dp_qmp_serdes_hbr, piano_dp_qmp_swing_hbr_rbr, piano_dp_qmp_pre_emphasis_hbr_rbr},
    {kDpHbr2Khz, piano_dp_qmp_serdes_hbr2, piano_dp_qmp_swing_hbr3_hbr2, piano_dp_qmp_pre_emphasis_hbr3_hbr2},
    {kDpHbr3Khz, piano_dp_qmp_serdes_hbr3, piano_dp_qmp_swing_hbr3_hbr2, piano_dp_qmp_pre_emphasis_hbr3_hbr2},
  };
  DpQmpPhySettings settings;
  for (const auto &rate : supported) {
    for (unsigned swing = 0; swing <= 4; ++swing) {
      for (unsigned pre = 0; pre <= 4; ++pre) {
        CHECK(lookupDpQmpPhy(rate.rateKhz, {0, 0}, settings, kDpHbr3Khz));
        const bool found = lookupDpQmpPhy(rate.rateKhz, {swing, pre}, settings, kDpHbr3Khz);
        CHECK(found == (swing + pre <= 3));
        if (found && swing + pre <= 3) {
          CHECK(settings.rate && settings.rate->link_clk_hz == rate.rateKhz * 1000u &&
                settings.rate->link_mbps == rate.rateKhz / 100 && settings.rate->serdes == rate.overlay &&
                settings.rate->serdes_count == 9);
          CHECK(settings.swing == rate.swing[swing][pre] && settings.preemphasis == rate.pre[swing][pre]);
        } else {
          CHECK(!settings.rate && !settings.swing && !settings.preemphasis);
        }
        const DpDrive drive = clampDpDrive(swing, pre);
        CHECK(drive.swing == std::min(swing, 3u) && drive.preemphasis == std::min(pre, 3 - drive.swing));
        CHECK(lookupDpQmpPhy(rate.rateKhz, drive, settings, kDpHbr3Khz));
      }
    }
  }
  for (uint32_t rate : {0u, kDpRbrKhz - 1, kDpHbr2Khz + 1, kDpHbr3Khz + 1, UINT32_MAX}) {
    CHECK(lookupDpQmpPhy(kDpHbr2Khz, {1, 0}, settings));
    CHECK(lookupDpQmpPhy(kDpHbr3Khz, {1, 0}, settings));
    CHECK(!lookupDpQmpPhy(rate, {0, 0}, settings));
    CHECK(!settings.rate && !settings.swing && !settings.preemphasis);
  }
  CHECK(!lookupDpQmpPhy(kDpHbrKhz, {0, UINT32_MAX}, settings));
  CHECK(!lookupDpQmpPhy(kDpHbrKhz, {UINT32_MAX, 0}, settings));
  CHECK((clampDpDrive(UINT32_MAX, UINT32_MAX) == DpDrive{3, 0}));
}

static void putDisplayIdType7(Block &block, size_t offset, const DpTiming &t, bool preferred = false)
{
  const uint32_t clock = t.pixelKhz - 1;
  block[offset + 0] = uint8_t(clock);
  block[offset + 1] = uint8_t(clock >> 8);
  block[offset + 2] = uint8_t(clock >> 16);
  block[offset + 3] = uint8_t((preferred ? 0x80 : 0) | (t.interlaced ? 0x10 : 0));
  const auto put16 = [&](size_t at, uint16_t v) {
    block[offset + at] = uint8_t(v);
    block[offset + at + 1] = uint8_t(v >> 8);
  };
  put16(4, uint16_t(t.hActive - 1));
  put16(6, uint16_t(t.hBlank - 1));
  put16(8, uint16_t((t.hSyncOffset - 1) | (t.hSyncPositive ? 0x8000 : 0)));
  put16(10, uint16_t(t.hSyncWidth - 1));
  put16(12, uint16_t(t.vActive - 1));
  put16(14, uint16_t(t.vBlank - 1));
  put16(16, uint16_t((t.vSyncOffset - 1) | (t.vSyncPositive ? 0x8000 : 0)));
  put16(18, uint16_t(t.vSyncWidth - 1));
}

// SAC G7u Pro-style 4K + 160 Hz gaming monitor and DSC-only 4K/5K hotplug + step-down paths.
static void testSacG7uProAndDscHotplug()
{
  constexpr DpTiming k4k160Did{1405440, 3840, 160, 48, 32, 2160, 36, 3, 5, true, false};
  constexpr DpTiming k4k144Did{1264896, 3840, 160, 48, 32, 2160, 36, 3, 5, true, false};
  constexpr DpTiming k4k120Did{1096800, 3840, 160, 48, 32, 2160, 125, 3, 5, true, false};
  constexpr DpTiming k5k60Did{967330, 5120, 360, 48, 32, 2880, 62, 3, 5, true, false};

  auto base = baseBlock(k4k60Cta, 2);
  putDtd(base, 72, k1440p60);
  seal(base.data());
  Block cta{2, 3, 7, 0, 0x42, 97, 118};
  seal(cta.data());
  // DisplayID v1.3 (0x13) Errata E9 Type VII (0x22, rev 1) block advertising 4K160, 4K144 and 4K120.
  Block did{0x70, 0x13, 63, 3, 0, 0x22, 0x01, 60};
  putDisplayIdType7(did, 8, k4k160Did, false);
  putDisplayIdType7(did, 28, k4k144Did, false);
  putDisplayIdType7(did, 48, k4k120Did, false);
  sealDisplayId(did);
  const auto sacWire = wireEdid({base, cta, did});

  EdidInfo sacEdid;
  CHECK(parseEdid(sacWire.data(), sacWire.size(), sacEdid) == Edid::Ok && sacEdid.modeCount == 7);
  // 2-slice 600 MP/s DSC 1.2a sink (dpcd[4] = 0x02, dpcd[11] = 6, dpcd[12] = 0 -> default 2560 px).
  const std::array<uint8_t, 16> dsc2Slice600{1, 0x21, 0, 0, 0x02, 0, 1, 0, 0, 1, 2, 6, 0};
  const std::array<uint8_t, 16> dsc4Slice600{1, 0x21, 0, 0, 0x0a, 0, 1, 0, 0, 1, 2, 6, 8};

  // (a) 4-lane HBR3: 4K160 filtered by PixelKhzCap, 4K144 filtered by Mixers (on uncompressed bandwidth first, and
  // rejected by mixers for DSC), 4K60 uncompressed default modes[0], 4K120 DSC admitted even on 2-slice 600 MP/s sink.
  {
    DpModeVerdict verdicts[EdidInfo::kMaxModes]{};
    auto m4 = buildDpExternalModes(sacEdid, {kDpHbr3Khz, 4}, DpPixelFormat::Rgb8, kDpHbr3Khz, verdicts);
    // Mode indices: 0=4K60 DTD, 1=1440p60 DTD, 2=VIC97, 3=VIC118, 4=4K160, 5=4K144, 6=4K120.
    // Note: dpStreamFits checks DP link bandwidth before PixelKhzCap in buildDpExternalModes; verify dpCarried rejects both 4K160 & 4K144 even with DSC!
    DpExternalTiming dummy{};
    CHECK(!dpCarried(sacEdid.modes[4], {kDpHbr3Khz, 4}, true, dummy)); // 1405440 / 2 > 675000 (PixelKhzCap)
    CHECK(!dpCarried(sacEdid.modes[5], {kDpHbr3Khz, 4}, true, dummy)); // mixerKhz 637507 > 575000 (Mixers)
    CHECK(dpCarried(sacEdid.modes[6], {kDpHbr3Khz, 4}, true, dummy));  // 1096800: 2 slices @ <= 575 MHz
    CHECK(m4.count == 2 && !m4.modes[0].dsc && m4.modes[0].pixelHz == 594000000 && m4.modes[1].pixelHz == 241500000);
    uint8_t raw2[16];
    std::copy(dsc2Slice600.begin(), dsc2Slice600.end(), raw2);
    addCompressedModes(m4, sacEdid, {kDpHbr3Khz, 4}, dpDscSinkCaps(raw2));
    CHECK(m4.count == 3 && !m4.modes[0].dsc && m4.modes[0].pixelHz == 594000000);
    CHECK(m4.modes[2].dsc && m4.modes[2].horizontal.active == 3840 && m4.modes[2].pixelHz == 1096800000 &&
          ((m4.modes[2].refresh16_16 + 32768) >> 16) == 120);

    // On a 4-slice 600 MP/s sink, both 4K120 CTA (1188 MHz) and 4K120 DisplayID (1096.8 MHz) are admitted.
    auto m4Four = buildDpExternalModes(sacEdid, {kDpHbr3Khz, 4}, DpPixelFormat::Rgb8, kDpHbr3Khz);
    uint8_t raw4[16];
    std::copy(dsc4Slice600.begin(), dsc4Slice600.end(), raw4);
    addCompressedModes(m4Four, sacEdid, {kDpHbr3Khz, 4}, dpDscSinkCaps(raw4));
    CHECK(m4Four.count == 4 && !m4Four.modes[0].dsc && m4Four.modes[2].dsc && m4Four.modes[3].dsc);
  }

  // (b) 2-lane HBR3 (Pin D USB 3.0 dock): 4K@60Hz (DSC) promoted to modes[0], 4K@120Hz (DSC) also admitted, 1440p60 retained.
  DpExternalTiming sac4k120Dsc{};
  {
    uint8_t raw2[16];
    std::copy(dsc2Slice600.begin(), dsc2Slice600.end(), raw2);
    auto m2 = buildDpExternalModes(sacEdid, {kDpHbr3Khz, 2}, DpPixelFormat::Rgb8, kDpHbr3Khz);
    CHECK(m2.count == 1 && m2.modes[0].horizontal.active == 2560 && !m2.modes[0].dsc);
    addCompressedModes(m2, sacEdid, {kDpHbr3Khz, 2}, dpDscSinkCaps(raw2));
    CHECK(m2.count == 3 && m2.preferred == 0 && m2.nativeIndex == 0);
    CHECK(m2.modes[0].dsc && m2.modes[0].horizontal.active == 3840 && m2.modes[0].pixelHz == 594000000);
    CHECK(!m2.modes[1].dsc && m2.modes[1].horizontal.active == 2560 && m2.modes[1].pixelHz == 241500000);
    CHECK(m2.modes[2].dsc && m2.modes[2].horizontal.active == 3840 && m2.modes[2].pixelHz == 1096800000);
    sac4k120Dsc = m2.modes[2];
  }

  // (c) 2-lane HBR3 -> HBR2 link-training step-down when 4K@120Hz DSC is chosen: keeps DSC alive and lands on 4K@60Hz DSC.
  {
    const std::vector<StatusBytes> noLock(5, kCrPending);
    HotplugSink sink{{{kDpHbr3Khz, 2}, noLock}, {{kDpHbr2Khz, 2}}};
    sink.caps = {0x14, 0x1e, 0xc4, 0x81, 0, 0, 1};
    sink.fecCap = 1;
    sink.dscCaps = dsc2Slice600;
    sink.edid = sacWire;
    DpHotplug port;
    port.choose(sac4k120Dsc);
    CHECK(port.hpd(sink, true, false, 2) == Hotplug::Active);
    CHECK(port.link().rateKhz == kDpHbr2Khz && port.link().lanes == 2);
    CHECK(sink.compressed && sink.runningMode.dsc && sink.runningMode.horizontal.active == 3840 &&
          sink.runningMode.vertical.active == 2160 && sink.runningMode.pixelHz == 594000000);
    CHECK(port.modes().count == 2 && port.modes().modes[0].dsc && port.modes().modes[0].pixelHz == 594000000 &&
          !port.modes().modes[1].dsc && port.modes().modes[1].horizontal.active == 2560);
  }

  // (d) DSC-only 4K and 5K monitors on a 2-lane dock (0 uncompressed modes fit): probes DSC instead of bailing out at NoMode.
  {
    // 4K DSC-only (594 MHz + 1096.8 MHz, no QHD/1080p) on 2-lane HBR3 and 2-lane HBR2.
    const auto base4kOnly = baseBlock(k4k60Cta, 1);
    Block did4k120{0x70, 0x13, 23, 3, 0, 0x22, 0x01, 20};
    putDisplayIdType7(did4k120, 8, k4k120Did, false);
    sealDisplayId(did4k120);
    const auto wire4kOnly = wireEdid({base4kOnly, did4k120});

    HotplugSink sink4k{{{kDpHbr2Khz, 2}}};
    sink4k.caps = {0x14, 0x1e, 0xc4, 0x81, 0, 0, 1};
    sink4k.fecCap = 1;
    sink4k.dscCaps = dsc2Slice600;
    sink4k.edid = wire4kOnly;
    DpHotplug port4k;
    CHECK(port4k.hpd(sink4k, true, false, 2) == Hotplug::Active);
    CHECK(port4k.link().rateKhz == kDpHbr2Khz && port4k.link().lanes == 2);
    CHECK(sink4k.runningMode.dsc && sink4k.runningMode.horizontal.active == 3840 && sink4k.runningMode.pixelHz == 594000000);
    CHECK(port4k.modes().count == 2 && port4k.modes().modes[0].pixelHz == 594000000 &&
          port4k.modes().modes[1].pixelHz == 1096800000);

    // 5K DSC-only (Base DTD 4K60 CTA 594 MHz + DisplayID 5K60 967.33 MHz: 0 uncompressed modes fit 2-lane HBR3/HBR2).
    Block did5k{0x70, 0x20, 23, 3, 0, 0x22, 0x01, 20};
    putDisplayIdType7(did5k, 8, k5k60Did, true);
    sealDisplayId(did5k);
    const auto wire5kOnly = wireEdid({base4kOnly, did5k});

    HotplugSink sink5k{{{kDpHbr2Khz, 2}}};
    sink5k.caps = {0x14, 0x1e, 0xc4, 0x81, 0, 0, 1};
    sink5k.fecCap = 1;
    sink5k.dscCaps = dsc4Slice600;
    sink5k.edid = wire5kOnly;
    DpHotplug port5k;
    CHECK(port5k.hpd(sink5k, true, false, 2) == Hotplug::Active);
    CHECK(port5k.link().rateKhz == kDpHbr2Khz && port5k.link().lanes == 2);
    CHECK(sink5k.runningMode.dsc && sink5k.runningMode.horizontal.active == 5120 &&
          sink5k.runningMode.vertical.active == 2880 && sink5k.runningMode.pixelHz == 967330000);
    CHECK(port5k.modes().count == 2 && port5k.modes().modes[0].horizontal.active == 5120 &&
          port5k.modes().modes[1].horizontal.active == 3840);
  }
}

int main()
{
  testEdidTimings();
  testCta4k120();
  testMalformedEdid();
  testHdmiVsdb();
  testDisplayId();
  testOddItems();
  testModeBudget();
  testTrainSuccess();
  testTrainFallback();
  testTrainErrors();
  testReceiverCaps();
  testStreamMath();
  testDsc();
  testBandwidthMatrix();
  testExternalModes();
  testCtaModesOnTrainedLink();
  testMinRate();
  testHotplug();
  testHotplugErrors();
  testHpdIrq();
  testBranchHotplug();
  testCompressedModes();
  testSacG7uProAndDscHotplug();
  testCachedEdidModeSwitch();
  testQmpTables();
  std::printf("PianoDp D0/D1/D2/D6 host tests: %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
