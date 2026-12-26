// SPDX-License-Identifier: GPL-2.0-or-later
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

enum managed_action { ManagedDrop, ManagedHeld, ManagedProcess };

// The private port also tags every PDU with the sender. Do not let
// retransmissions, a stale peer or an unrelated Personal LINK consume a slot.
static inline enum managed_action managed_receive(struct managed_join *j, uint32_t generation, uint8_t suite,
                                                   const uint8_t peer[6], const uint8_t expected[6],
                                                   const uint8_t *pdu, size_t size, uint64_t now)
{
  if (!managed_akm(suite) || !generation || j->generation != generation || managed_expired(j, now) ||
      memcmp(peer, expected, 6) || size < 99 || size > sizeof j->first || pdu[1] != 3) return ManagedDrop;
  const unsigned bytes = 4 + ((unsigned)pdu[2] << 8) + pdu[3];
  if (bytes < 99 || bytes > size || 99u + (pdu[97] << 8 | pdu[98]) > bytes) return ManagedDrop;
  if (j->ready) return ManagedProcess;
  // Only an RSN pairwise M1 with the negotiated descriptor can wait.
  if (j->held || pdu[4] != 2 ||
      ((pdu[5] << 8 | pdu[6]) & 0x1fff) != (suite == 5 ? 0x8b : 0x8a)) return ManagedDrop;
  memcpy(j->first, pdu, bytes);
  j->held = (uint16_t)bytes;
  return ManagedHeld;
}
