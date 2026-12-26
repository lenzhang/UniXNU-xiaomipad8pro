// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: Piano managed join. Native handoff reference and licence in UPSTREAM.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "../../../package/PianoWifi/PianoWifiNet.h"

// No Personal profile or secret in the scheduling state. The enclosing handshake
// owns the system result and is wiped with this slot on every terminal edge.
struct managed_join {
  uint32_t generation;
  uint64_t deadline_ms;
  bool ready;
  uint16_t held;
  uint8_t first[PIANO_WIFI_8021X_EAPOL_MAX];
};

static inline bool managed_akm(uint8_t suite) { return suite == 1 || suite == 5; }

static inline void managed_forget_frame(struct managed_join *j)
{
  volatile uint8_t *bytes = j->first;
  for (unsigned i = 0; i < j->held; ++i) bytes[i] = 0;
  j->held = 0;
}

static inline void managed_begin(struct managed_join *j, uint32_t generation, uint64_t now)
{
  managed_forget_frame(j);
  j->generation = generation;
  j->ready = false;
  j->deadline_ms = generation ? now + 60000 : 0;
}

static inline bool managed_expired(const struct managed_join *j, uint64_t now)
{
  return j->deadline_ms && now >= j->deadline_ms;
}

static inline bool managed_success(struct managed_join *j, uint32_t generation, uint64_t now)
{
  if (!generation || j->generation != generation || j->ready || managed_expired(j, now)) return false;
  j->ready = true;
  j->deadline_ms = now + 9500;
  return true;
}

static inline bool managed_hold(struct managed_join *j, uint32_t generation, uint8_t suite,
                                const uint8_t *pdu, size_t size, uint64_t now)
{
  if (!managed_akm(suite) || !generation || j->generation != generation || j->ready ||
      j->held || managed_expired(j, now) || size < 99 || size > sizeof j->first) return false;
  // Only an RSN pairwise M1 with the agreed descriptor. Exclude Ethernet padding.
  const unsigned bytes = 4 + ((unsigned)pdu[2] << 8) + pdu[3];
  if (bytes < 99 || bytes > size || pdu[1] != 3 || pdu[4] != 2 ||
      ((pdu[5] << 8 | pdu[6]) & 0x1fff) != (suite == 5 ? 0x8b : 0x8a) ||
      99u + (pdu[97] << 8 | pdu[98]) > bytes) return false;
  memcpy(j->first, pdu, bytes);
  j->held = (uint16_t)bytes;
  return true;
}
