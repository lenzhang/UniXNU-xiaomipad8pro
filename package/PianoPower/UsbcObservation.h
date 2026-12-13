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

// Serialized by the relay lock. Keep the identity through temporary invalid
// samples so a committed detach or partner change can never resurrect a PAN.
class UsbcDpObservation {
 public:
    const PianoUsbcDpObservation &get() const { return sample_; }

    void revoke()
    {
        ++sample_.epoch;
        ++sample_.pending_epoch;
        sample_.ucsi.ready = sample_.ucsi.valid = 0;
        sample_.ucsi.host_flags &= ~PIANO_USBC_DP_RESAMPLE;
        identity_ = 0;
    }

    void holdForSleep()
    {
        sample_.ucsi.valid = 0;
        sample_.ucsi.host_flags |= PIANO_USBC_DP_RESAMPLE;
    }

    void publish(PianoUsbcObservation s, uint64_t request, uint64_t committed)
    {
        const uint32_t identity = s.valid && s.status_bytes >= 9
            ? (uint32_t(s.status[3]) << 8 | s.status[2]) & 0xe018u : 0;
        const bool changed = identity_ && s.valid && identity != identity_;
        const bool generationChanged = s.generation != sample_.ucsi.generation;
        const bool lostReady = sample_.ucsi.ready && !s.ready;
        if (changed || (identity_ && generationChanged)) ++sample_.pending_epoch;
        if (generationChanged || lostReady || changed) ++sample_.epoch;
        if (generationChanged) identity_ = 0;
        if (s.valid) identity_ = identity & 8 ? identity : 0;  // connected, power direction and partner
        sample_.ucsi = s;
        sample_.status_request = request;
        sample_.committed_status_request = committed;
    }

 private:
    PianoUsbcDpObservation sample_{};
    uint32_t identity_ = 0;
};

// The charger worker requires a GET initiated after the wake, even if an
// in-flight GET that predated sleep commits while the system is coming up.
class DpResumeFence {
 public:
    bool transition(uint64_t power, uint64_t request)
    {
        if (power == power_) return false;
        power_ = power;
        after_ = request;
        waiting_ = true;
        return true;
    }

    bool blocks(uint64_t committed)
    {
        if (power_ & 1u) return true;
        if (waiting_ && committed > after_) waiting_ = false;
        return waiting_;
    }

 private:
    uint64_t power_ = 0, after_ = 0;
    bool waiting_ = false;
};

// Under the receive-ring lock. A route edge blocks the live witness as soon
// as transport receives it, even while the charger worker is busy.
class UsbcDpPanGate {
 public:
    uint64_t receive(const uint8_t *data, uint32_t size, bool &changed)
    {
        changed = false;
        if (size < 13 || piano_contract_u32(data) != 0x800c || data[8] != 0x16 || data[12] != 0)
            return 0;
        uint32_t route = 0;
        // header type 1 or 2: the SM8750 firmware sends PMIC_GLINK_NOTIFY (2) for PANs (dock capture 2026-12-13)
        const uint32_t type = size == 32 ? piano_contract_u32(data + 4) : 0;
        if (size == 32 && (type == 1 || type == 2) &&
            piano_contract_u32(data + 8) == 0xff010016 && (data[20] & 0x40))
            route = uint32_t(data[13]) << 16 | uint32_t(data[14]) << 8 | (data[20] & 0x7f);
        if (route != route_) {
            route_ = route;
            ++sequence_;
            changed = pending_ = true;
        }
        return sequence_;
    }

    void delivered(uint64_t sequence) { if (sequence && sequence == sequence_) pending_ = false; }
    bool pending() const { return pending_; }

    void reset()
    {
        ++sequence_;
        route_ = 0;
        pending_ = false;
    }

 private:
    uint64_t sequence_ = 0;
    uint32_t route_ = 0;
    bool pending_ = false;
};
