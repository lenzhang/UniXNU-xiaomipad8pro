// SPDX-License-Identifier: GPL-2.0-or-later
// NativeGopDisplay's display holds (UniXNU-piano 2026-12-14, private analysis ANALYSIS-ws-frame-serialization-1214), portable and
// host-tested (tests/gop_display_hold_host.cpp): no kernel header, no allocation, owners are opaque pointers that are compared, never
// dereferenced.
//
// Why. A swap is programmed (and records the newest GPU fence handed out, the fence rule of docs/drivers/gpu.md) synchronously in
// WindowServer's swap_submit, right after SkyLight's MetalContext::Flush. So Flush's commitAndWaitUntilSubmitted had to wait until the
// Metal runtime scheduled the frame's command buffer (the encode thread lowered every call and Turnip submitted it): only then does the
// newest fence cover the frame. On pad2 that wait was ~10 ms of every ~32 ms drag frame on ws_main_thread, serialized with the encode
// thread's lowering (S36p30 spindumps, 2026-12-14). With a hold the commit returns at once: the NativeAdrenoMetal frontend takes a hold
// before it commits (the hand-off method NGP_METHOD_HOLD through PianoA830's tunnel) and ends it when the runtime scheduled the command
// buffer; a swap submitted while a hold taken before it is outstanding stays queued (swap_begin_gated) until the hold ends, so it is
// programmed, and reads its fence, after the frame's work was submitted. The ordering is the one the wait gave, moved off WindowServer's
// frame thread onto the display's work loop.
//
// The rules:
// - take: a ticket (never 0) for owner (the WindowServer task), or 0 when all kSlots are in use (the frontend then waits as before).
// - end: only the owner's own outstanding ticket; anything else (already ended, expired, dropped, another owner's) is a stray.
// - drop: an owner's hand-off connection closed (the process died): its holds end.
// - check: a swap submitted at submittedAt (0: unknown, then every outstanding hold counts) waits while a hold taken at or before that
//   time is outstanding. A hold older than guard (the GPU fence wait's hang guard) expires: a scheduler that never answers may hold
//   the display no longer than a GPU that never retires a fence. An expired hold's frame is still not on the ring, so the newest fence
//   does not cover it: every swap it covers is DROPPED (Verdict::expired; the display keeps the last programmed image) rather than
//   programmed on an earlier fence (stale or partial pixels; SOL review of 12-21). The expired entry stays (stale, no longer waited
//   on) until its late end (the frame reached the ring: later swaps are covered again), the owner's drop, or the owner's end of a
//   hold taken after it (its FIFO moved past the stalled frame). In the last case the interval from the stale hold's take to the
//   later hold's take stays poisoned: a swap submitted inside it is dropped even if it is checked later. A stale hold nothing
//   resolves is abandoned after kAbandonGuards guards (interval poisoned up to then), so a leaked ticket cannot freeze the display.
#pragma once

#include <stdint.h>

namespace gophold {

constexpr unsigned kSlots = 8;

enum class Verdict : uint8_t { go, wait, expired };

struct Stats {
    uint64_t taken = 0, ended = 0, refused = 0, strays = 0, dropped = 0, expired = 0;
    uint64_t late = 0;      // ends of expired (stale) holds
    uint64_t cleared = 0;   // stale holds cleared by a later hold's end (their interval poisoned)
    uint64_t abandoned = 0; // stale holds removed after kAbandonGuards guards without any end (their interval poisoned)
};

// A stale hold nobody resolves (a leaked ticket, or a table full of stale holds so no later hold can be taken and ended) is removed
// after this many guards: the swaps submitted while it was outstanding stay dropped, later ones program (no permanent freeze).
constexpr uint64_t kAbandonGuards = 8;

class Table {
    struct Entry {
        uint64_t ticket = 0;   // 0: free
        const void *owner = nullptr;
        uint64_t takenAt = 0;
        bool stale = false;    // expired: no longer waited on, but its swaps are dropped
    };
    Entry fEntries[kSlots] = {};
    uint64_t fNext = 1;
    uint64_t fPoisonFrom = 0, fPoisonTo = 0;   // [from, to): swaps submitted here are dropped (to == 0: none)
    const void *fLastEndOwner = nullptr;       // the newest hold ended on time, by take time
    uint64_t fLastEndTakenAt = 0;

    void poison(uint64_t from, uint64_t to)
    {
        if (to <= from)
            return;
        if (!fPoisonTo) {
            fPoisonFrom = from;
            fPoisonTo = to;
            return;
        }
        fPoisonFrom = from < fPoisonFrom ? from : fPoisonFrom;
        fPoisonTo = to > fPoisonTo ? to : fPoisonTo;
    }

    // A stale hold whose owner already ended a later one: its frame is not on the ring, a later one is. Drop the swaps
    // submitted between the two takes (the stale frame's); swaps after the later take are covered by its end.
    void clear(Entry &entry, uint64_t laterTakenAt)
    {
        poison(entry.takenAt, laterTakenAt);
        entry = {};
        ++stats.cleared;
    }

public:
    Stats stats;

    uint64_t take(const void *owner, uint64_t now)
    {
        if (owner)
            for (Entry &entry : fEntries)
                if (!entry.ticket) {
                    entry = {fNext++, owner, now};
                    ++stats.taken;
                    return entry.ticket;
                }
        ++stats.refused;
        return 0;
    }

    bool end(const void *owner, uint64_t ticket)
    {
        Entry *found = nullptr;
        if (ticket)
            for (Entry &entry : fEntries)
                if (entry.ticket == ticket && entry.owner == owner)
                    found = &entry;
        if (!found) {
            ++stats.strays;
            return false;
        }
        ++stats.ended;
        if (found->stale) {
            ++stats.late;   // the stalled frame reached the ring: swaps after it are covered again
        } else {
            // The owner's FIFO moved past every stale hold it took earlier. Their frames' swaps stay dropped.
            for (Entry &entry : fEntries)
                if (entry.ticket && entry.stale && entry.owner == owner && entry.takenAt < found->takenAt)
                    clear(entry, found->takenAt);
            if (owner != fLastEndOwner || found->takenAt > fLastEndTakenAt) {
                fLastEndOwner = owner;
                fLastEndTakenAt = found->takenAt;
            }
        }
        *found = {};
        return true;
    }

    unsigned drop(const void *owner)
    {
        if (owner == fLastEndOwner)
            fLastEndOwner = nullptr;
        unsigned dropped = 0;
        for (Entry &entry : fEntries)
            if (entry.ticket && entry.owner == owner) {
                entry = {};
                ++dropped;
            }
        stats.dropped += dropped;
        return dropped;
    }

    unsigned outstanding() const
    {
        unsigned count = 0;
        for (const Entry &entry : fEntries)
            count += entry.ticket != 0;
        return count;
    }

    // go: program it; wait: keep it queued; expired: drop it (a hold covering it expired before its frame reached the ring).
    Verdict check(uint64_t submittedAt, uint64_t now, uint64_t guard)
    {
        const uint64_t before = submittedAt && submittedAt <= now ? submittedAt : now;
        bool wait = false, expired = submittedAt && fPoisonTo && submittedAt >= fPoisonFrom && submittedAt < fPoisonTo;
        for (Entry &entry : fEntries) {
            if (!entry.ticket || entry.takenAt > before)
                continue;   // free, or taken after the swap was submitted (the next frame's): not this swap's
            if (!entry.stale && now - entry.takenAt >= guard) {
                entry.stale = true;
                ++stats.expired;
                if (entry.owner == fLastEndOwner && fLastEndTakenAt > entry.takenAt) {
                    clear(entry, fLastEndTakenAt);   // a later frame of the owner already reached the ring
                    expired |= !submittedAt || (submittedAt >= fPoisonFrom && submittedAt < fPoisonTo);
                    continue;
                }
            }
            if (entry.stale && now - entry.takenAt >= kAbandonGuards * guard) {
                poison(entry.takenAt, now);
                entry = {};
                ++stats.abandoned;
                expired |= !submittedAt || (submittedAt >= fPoisonFrom && submittedAt < fPoisonTo);
                continue;
            }
            if (entry.stale)
                expired = true;
            else
                wait = true;
        }
        return wait ? Verdict::wait : expired ? Verdict::expired : Verdict::go;
    }

    unsigned stale() const
    {
        unsigned count = 0;
        for (const Entry &entry : fEntries)
            count += entry.ticket && entry.stale;
        return count;
    }
};

}  // namespace gophold
