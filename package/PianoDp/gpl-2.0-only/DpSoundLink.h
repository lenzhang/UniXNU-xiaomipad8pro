// SPDX-License-Identifier: GPL-2.0-only
// Sound on the SM8750 DisplayPort link: the secondary data packets of a two-channel stream, the audio clock regeneration word, the
// level a blanking interval must keep for them, and the enable. Registers, values and order are Linux's
// (drivers/gpu/drm/msm/dp/dp_audio.c msm_dp_audio_setup_sdp, _setup_acr, _safe_to_exit_level, _enable; dp_reg.h), by way of
// yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/dp/DpSource.h (audioOn, audioOff, dpSdpParity).
// Copyright (c) 2016-2020, The Linux Foundation. All rights reserved.
// Copyright (c) 2026 hvp4cjj6yj
#pragma once
#include <stdint.h>

namespace sm8750dp {

// Offsets in the controller's link block.
constexpr uint32_t kSoundConfig = 0x200, kSoundAcr = 0x210, kSoundSdpConfig = 0x228, kSoundSdpConfig2 = 0x22c, kSoundLevels = 0x44;
constexpr uint32_t kSoundEnable = 1u << 0, kSoundSdps = 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6 | 1u << 20, kSoundSdpFromRegisters = 3u;
constexpr uint32_t kSoundLevelsKept = 0xfe0;

struct DpSoundSdp {
  uint32_t offset;
  uint8_t header[4];
};
// Stream, time stamp, infoframe, copy management and ISRC, for two channels.
constexpr DpSoundSdp kSoundSdpHeaders[] = {
  {0x240, {0, 0x02, 0, 1}},  {0x230, {0, 0x01, 0x17, 0x44}}, {0x2a8, {0, 0x84, 0x1b, 0x44}},
  {0x278, {0, 0x05, 0x0f, 0}}, {0x290, {0, 0x06, 0x0f, 0}},
};

constexpr uint8_t dpSdpParity(uint8_t byte)
{
  unsigned x0 = 0, x1 = 0;
  for (unsigned shift = 0; shift < 8; shift += 4) {
    const unsigned c = (byte >> shift & 15) ^ x1, top = c >> 3;
    x1 = x0 ^ ((c ^ c << 1 ^ top * 3) & 15);
    x0 = (c << 1 & 15) ^ top * 3;
  }
  return uint8_t(x1 | x0 << 4);
}

// The ACR word's link rate selector, or -1.
constexpr int dpSoundRate(uint32_t rateKhz)
{
  return rateKhz == 162000 ? 0 : rateKhz == 270000 ? 1 : rateKhz == 540000 ? 2 : rateKhz == 810000 ? 3 : -1;
}
constexpr uint32_t dpSoundLevel(unsigned lanes) { return lanes == 4 ? 5 : lanes == 2 ? 8 : 14; }

// Io: read(offset), UINT32_MAX while the link block has no clock, and write(offset, word). True once the enable reads back.
template <class Io> bool dpSoundOn(Io &io, uint32_t rateKhz, unsigned lanes)
{
  const int rate = dpSoundRate(rateKhz);
  const uint32_t sdp = io.read(kSoundSdpConfig), sdp2 = io.read(kSoundSdpConfig2), levels = io.read(kSoundLevels),
                 config = io.read(kSoundConfig);
  if (rate < 0 || sdp == UINT32_MAX || sdp2 == UINT32_MAX || levels == UINT32_MAX || config == UINT32_MAX) return false;
  io.write(kSoundSdpConfig, sdp | kSoundSdps);
  io.write(kSoundSdpConfig2, sdp2 & ~kSoundSdpFromRegisters);
  for (const DpSoundSdp &s : kSoundSdpHeaders)
    for (unsigned i = 0; i < 4; i += 2)
      io.write(s.offset + 2 * i, s.header[i] | uint32_t(dpSdpParity(s.header[i])) << 8 | uint32_t(s.header[i + 1]) << 16 |
                                   uint32_t(dpSdpParity(s.header[i + 1])) << 24);
  io.write(kSoundAcr, 1u << 31 | 1u << 14 | 1u << 8 | uint32_t(rate) << 4);
  io.write(kSoundLevels, (levels & kSoundLevelsKept) | dpSoundLevel(lanes));
  io.write(kSoundConfig, config | kSoundEnable);
  const uint32_t now = io.read(kSoundConfig);
  return now != UINT32_MAX && (now & kSoundEnable);
}

// True once the enable reads back clear.
template <class Io> bool dpSoundOff(Io &io)
{
  const uint32_t config = io.read(kSoundConfig);
  if (config == UINT32_MAX) return false;
  if (config & kSoundEnable) io.write(kSoundConfig, config & ~kSoundEnable);
  const uint32_t now = io.read(kSoundConfig);
  return now != UINT32_MAX && !(now & kSoundEnable);
}

}  // namespace sm8750dp
