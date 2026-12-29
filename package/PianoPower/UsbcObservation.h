/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
#pragma once
#include "ChargeContract.h"
#include "../include/PianoUsbcContract.h"

#define PIANO_USBC_NOTIFY_GRACE_MS 1000u

static inline uint64_t piano_usbc_observation_deadline(uint64_t start_ms, uint64_t duration_ms)
{
    return duration_ms > UINT64_MAX - start_ms ? UINT64_MAX : start_ms + duration_ms;
}

/* Called only by the command owner's worker, after serviceMca. An ACK's
 * MessageIn is never exposed as connector status. No commands are generated. */
static inline PianoUsbcObservation piano_usbc_observe(const PianoChargeContract *c,
                                                     int owned, int ready, uint64_t now_ms)
{
    PianoUsbcObservation s = {};
    s.version = PIANO_USBC_OBSERVATION_VERSION;
    s.owned = owned != 0;
    s.ready = owned && ready && c->linked && c->initialized && !c->quarantined;
    s.generation = c->port_generation; s.seq = c->seq;
    s.updated_ms = c->updated_ms;
    s.expires_ms = piano_usbc_observation_deadline(c->updated_ms, PIANO_CONTRACT_FRESH_MS);
    s.valid = s.ready && c->status_bytes >= 9 && !c->port_revoked &&
              now_ms >= c->updated_ms && now_ms - c->updated_ms <= PIANO_CONTRACT_FRESH_MS;
    if (c->notify_pending || c->port_probe_ms) {
        // Keep the last physical route only while the owner is identifying
        // an indication. A confirmed detach or power/partner change revokes it.
        const uint64_t start = c->port_probe_ms ? c->port_probe_ms : c->notify_ms;
        const uint64_t notify_deadline = piano_usbc_observation_deadline(start, PIANO_USBC_NOTIFY_GRACE_MS);
        if (notify_deadline < s.expires_ms) s.expires_ms = notify_deadline;
        s.valid = s.valid && now_ms >= start && now_ms - start <= PIANO_USBC_NOTIFY_GRACE_MS;
        s.host_flags |= PIANO_USBC_HOST_STATUS_HELD;
    }
    s.ucsi_version = c->version; s.connector = c->connector;
    if (s.valid) {
        s.status_bytes = c->status_bytes;
        for (unsigned i = 0; i != 16; ++i) s.status[i] = c->status_raw[i];
    }
    return s;
}
