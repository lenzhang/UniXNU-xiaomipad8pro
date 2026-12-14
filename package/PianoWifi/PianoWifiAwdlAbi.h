// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi's own small AWDL ABI: the plain-C types and Apple channel helpers that WifiAwdlCore.h (the control plane's
// Apple80211 IOCTL engine, docs/drivers/wifi-awdl.md) needs from its host. Written for this tree (the reference engine's
// nw_abi.h carries no licence header and is not used); the values follow what PianoWifi already advertises on en0
// (WifiApple80211.h kChan*/kPhy*, host-checked in tests/awdl_core_host.cpp). Milestone M0 fills pw_awdl_status from the
// loopback RF stub; M1 will fill it from the real engine.
#ifndef PIANO_WIFI_AWDL_ABI_H
#define PIANO_WIFI_AWDL_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PW_AWDL_MAX_PEERS 16u
#define PW_AWDL_BW_20 20u

// apple80211_channel flags (the values en0 answers with, WifiApple80211.h kChan*).
#define PW_AWDL_CH_FLAG_20MHZ  0x2u
#define PW_AWDL_CH_FLAG_2GHZ   0x8u
#define PW_AWDL_CH_FLAG_5GHZ   0x10u
#define PW_AWDL_CH_FLAG_ACTIVE 0x80u
// PHY_MODE answer: the supported set (auto|11a|11b|11g|11n|11ac|11ax) and the active mode (11ac).
#define PW_AWDL_PHY_SUPPORTED 0x19fu
#define PW_AWDL_PHY_ACTIVE    0x80u

struct pw_awdl_channel {          // apple80211_channel, 12 bytes
  uint32_t version;
  uint32_t channel;
  uint32_t flags;
};

// One received AWDL action frame (the engine's RX meta; the loopback stub builds these for tests).
struct pw_awdl_action_meta {
  uint8_t  src_mac[6];
  uint8_t  bssid[6];
  uint32_t freq_mhz;
  int32_t  rssi_dbm;
  uint64_t rx_ts_us;
};

struct pw_awdl_peer_info {
  uint8_t  mac[6];
  int32_t  rssi_dbm;
  uint8_t  version;
  uint32_t last_freq_mhz;
  uint32_t age_ms;
};

// What the RF engine reports; zero in M0 apart from `enabled` and the stub's chanseq (no RF, no peers).
struct pw_awdl_status {
  uint8_t  enabled;
  uint8_t  is_master;
  uint8_t  master_mac[6];
  uint8_t  chanseq[16];
  uint32_t current_freq_mhz;
  uint32_t self_metric, master_metric, dist_to_master, master_counter;
  uint32_t tx_psf, tx_mif, rx_psf, rx_mif, tx_data, rx_data, rx_dropped;
  uint32_t peer_count;
  struct pw_awdl_peer_info peers[PW_AWDL_MAX_PEERS];
};

// 2.4 GHz 1..13, 5 GHz 36..177 (5000 + 5 ch), channel 14; 0 for anything else.
static inline uint32_t pw_awdl_channel_number(uint32_t mhz) {
  if (mhz == 2484u) return 14u;
  if (mhz >= 2412u && mhz <= 2472u && ((mhz - 2407u) % 5u) == 0u) return (mhz - 2407u) / 5u;
  if (mhz >= 5160u && mhz <= 5885u && (mhz % 5u) == 0u) return (mhz - 5000u) / 5u;
  return 0u;
}

static inline uint32_t pw_awdl_channel_flags(uint32_t mhz, uint32_t bw_mhz) {
  (void)bw_mhz;  // AWDL runs 20 MHz channels; supported-list entries stay 20 MHz like en0's
  if (mhz == 0u) return 0u;
  return PW_AWDL_CH_FLAG_20MHZ | (mhz >= 4900u ? PW_AWDL_CH_FLAG_5GHZ : PW_AWDL_CH_FLAG_2GHZ);
}

// Channel number + Apple flags back to MHz; 0 when the flags name no band.
static inline uint32_t pw_awdl_channel_mhz(uint32_t ch, uint32_t flags) {
  if (flags & PW_AWDL_CH_FLAG_5GHZ) return ch >= 32u && ch <= 177u ? 5000u + 5u * ch : 0u;
  if (flags & PW_AWDL_CH_FLAG_2GHZ) {
    if (ch >= 1u && ch <= 13u) return 2407u + 5u * ch;
    if (ch == 14u) return 2484u;
  }
  return 0u;
}

// awdl0's CARD_CAPABILITIES base (23 bytes): the bits en0 advertises that an AWDL peer interface shares
// (WifiApple80211.h kCapBits without the SAE lane); the caller adds bit 32 and keeps NAN bit 72 clear.
#define PW_AWDL_CAPS_BASE_BITS_N 11u
static inline void pw_awdl_caps_fill(uint8_t *caps /* 23 bytes */) {
  static const uint8_t bits[PW_AWDL_CAPS_BASE_BITS_N] = { 1, 2, 3, 6, 9, 10, 13, 14, 17, 19, 46 };
  for (size_t i = 0; i < PW_AWDL_CAPS_BASE_BITS_N; i++) caps[bits[i] / 8u] |= (uint8_t)(1u << (bits[i] % 8u));
}

#ifdef __cplusplus
}
#endif
#endif
