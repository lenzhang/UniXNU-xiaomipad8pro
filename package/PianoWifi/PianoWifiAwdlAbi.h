// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi's own small AWDL ABI: the plain-C types, channel helpers, and PianoWifi <-> PianoWifiEthernet boundary that
// WifiAwdlCore.h (awdl0 control plane) and WifiAwdlEngine.h (WMI/HTT/DP RF engine) share (docs/drivers/wifi-awdl.md).
// Written for this tree (the reference engine's nw_abi.h carries no licence header and is not used); the values follow what
// PianoWifi already advertises on en0 (WifiApple80211.h kChan*/kPhy*, host-checked in tests/awdl_core_host.cpp).
#ifndef PIANO_WIFI_AWDL_ABI_H
#define PIANO_WIFI_AWDL_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <sys/kpi_mbuf.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define PW_AWDL_MAX_PEERS 16u
#define PW_AWDL_BW_20 20u
#define PW_AWDL_MAX_ETH_FRAME 1514u
#define PW_AWDL_NODE_LQM_GOOD 100
#define PW_AWDL_NODE_NPM_GOOD 100
#define PW_AWDL_IFT_ETHER 6u
#define PW_AWDL_AF_LINK 18u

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

// One received AWDL action frame from the ladder's bounded RX ring.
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

struct pw_awdl_status {
  uint8_t  enabled;
  uint8_t  is_master;
  uint8_t  escalated;
  uint8_t  ch6_active;
  uint8_t  offchan_services;
  uint8_t  master_mac[6];
  uint8_t  chanseq[16];
  uint32_t current_freq_mhz;
  uint32_t self_metric, master_metric, dist_to_master, master_counter;
  uint32_t tx_psf, tx_mif, rx_psf, rx_mif, tx_data, rx_data, rx_dropped;
  uint32_t tx_offchan_data, tx_offchan_fallback, tx_offchan_completions, rx_data_dedup;
  uint32_t tx_data_acked, tx_data_failed, tx_data_retries;   // unicast: by the firmware's completions, not by what was queued
  uint32_t peer_count;
  struct pw_awdl_peer_info peers[PW_AWDL_MAX_PEERS];
};

// Election parameters plumbed from IOC 122 (ELECTION_ID), IOC 126 (ELECTION_METRIC), and IOC 155 (ELECTION_PARAMS).
struct pw_awdl_election_params {
  uint32_t has_id;
  uint32_t election_id;
  uint32_t has_metric;
  uint32_t self_metric;
  uint32_t has_counter;
  uint32_t master_counter;
};

// Callbacks from PianoWifi (RF/WMI/DP engine) up to PianoWifiEthernet (awdl0 control plane & IOUC ring).
// Always invoked outside PianoWifi's leaf AWDL lock so awdl0 may acquire its own lock safely.
struct pw_awdl_events {
  void *ctx;
  void (*action_rx)(void *ctx, const struct pw_awdl_action_meta *meta, const uint8_t *action_body, size_t len);
  void (*state_changed)(void *ctx, const struct pw_awdl_status *status);
  void (*chanseq_changed)(void *ctx);
  void (*data_rx)(void *ctx, const uint8_t *eth, size_t len);
};

// Inter-kext boundary exported by PianoWifi and called by PianoWifiEthernet (PianoWifiAwdl.h).
// Inert (no-op / zero status) while the radio has no AWDL side: piano_wifi_awdl_available() is 0.
int  piano_wifi_awdl_available(void);
int  piano_wifi_awdl_attach(const struct pw_awdl_events *ev);
void piano_wifi_awdl_detach(void *ctx);
int  piano_wifi_awdl_configure(int enable, uint32_t oper_mode, const uint8_t *mac);
int  piano_wifi_awdl_set_chanseq(const uint16_t *freqs_mhz, size_t count);
int  piano_wifi_awdl_set_election_params(const struct pw_awdl_election_params *params);
int  piano_wifi_awdl_set_service_tlvs(const uint8_t *tlvs, size_t len);
int  piano_wifi_awdl_tx_action(const uint8_t *dst_mac, uint32_t freq_mhz, const uint8_t *action_body, size_t len);
void piano_wifi_awdl_interface_up(void *ctx, int up);
#ifdef KERNEL
int  piano_wifi_awdl_tx_data(mbuf_t packet, size_t len); // borrows packet for one nonblocking copy
#endif
void piano_wifi_awdl_status_get(struct pw_awdl_status *out);
void piano_wifi_awdl_country_get(char cc[3]);
void piano_wifi_awdl_sleep_quiesce(void);
void piano_wifi_awdl_wake_worker(void);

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
