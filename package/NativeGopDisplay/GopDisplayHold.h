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
// - end: only the owner's own outstanding ticket, including one whose swap guard expired.
// - drop: an owner's hand-off connection closed (the process died): its holds end.
// - check: a swap submitted at submittedAt (0: unknown, then every outstanding hold counts) waits while a hold taken at or before that
//   time is outstanding. A hold older than guard (the GPU fence wait's hang guard) expires: a scheduler that never answers may hold
//   the display no longer than a GPU that never retires a fence. An expired hold's frame is still not on the ring, so the newest fence
//   does not cover it: every swap it covers is DROPPED (Verdict::expired; the display keeps the last programmed image) rather than
//   programmed on an earlier fence. A guard-expired hold keeps its slot and covers retries until its owner ends it,
//   fails it, or closes the connection. Other command queues in the same task can finish while this producer is stalled.
#pragma once

#include <stdint.h>

namespace gophold {

constexpr unsigned kSlots = 8;

enum class Verdict : uint8_t { go, wait, expired };

// The failed frame's half-open interval in the family's submission clock.
struct Failure {
    uint64_t from = 0, until = 0;
    bool covers(uint64_t submittedAt) const { return submittedAt && submittedAt >= from && submittedAt < until; }
};

// Submission ordering uses the family's continuous clock. The hang guard measures awake time.
struct Time {
    uint64_t continuous, absolute;
    constexpr Time(uint64_t ticks) : Time(ticks, ticks) {}
    constexpr Time(uint64_t continuous, uint64_t absolute) : continuous(continuous), absolute(absolute) {}
};

struct Stats {
    uint64_t taken = 0, ended = 0, refused = 0, strays = 0, dropped = 0, expired = 0;
    uint64_t late = 0;      // ends of expired (stale) holds
    uint64_t cleared = 0, abandoned = 0;  // retained for the existing counter interface
    uint64_t failed = 0;    // holds ended as failed (their frame never got a covering submission; its swaps dropped)
};

constexpr unsigned kRecentHolds = 8;
struct Incident {
    enum class Kind : uint8_t { empty, expired, stray };
    uint64_t ticket = 0;
    Time takenAt{0}, checkedAt{0};
    uint64_t swapSubmittedAt = 0, guard = 0, endedAbsolute = 0;
    uint32_t swapID = 0;
    Kind kind = Kind::empty;
};

// NGP_METHOD_HOLD's end carries this bit in the ticket when the frame failed before all its writes were submitted (tickets count
// up from 1 and never reach it). A kernel without it finds no such ticket (a stray) and leaves the hold to its guard.
constexpr uint64_t kFailedEnd = 1ull << 63;

class Table {
    struct Entry {
        uint64_t ticket = 0;   // 0: free
        const void *owner = nullptr;
        Time takenAt{0};
        bool stale = false;    // expired: no longer waited on, but its swaps are dropped
        uint64_t nextTakenAt = 0;  // the next take by this owner, even if it ends before this hold
    };
    Entry fEntries[kSlots] = {};
    uint64_t fNext = 1;
    Failure fFailure;  // published until the display gates have removed every covered queued request
    Incident fRecent[kRecentHolds] = {};
    unsigned fNextIncident = 0;

    void record(const Incident &incident)
    {
        fRecent[fNextIncident] = incident;
        fNextIncident = (fNextIncident + 1) % kRecentHolds;
    }

    void recordEnd(uint64_t ticket, uint64_t endedAbsolute)
    {
        for (auto &incident : fRecent)
            if (incident.ticket == ticket && incident.kind == Incident::Kind::expired) {
                incident.endedAbsolute = endedAbsolute;
                break;
            }
    }

public:
    Stats stats;

    void recent(Incident (&out)[kRecentHolds]) const
    {
        for (unsigned i = 0; i < kRecentHolds; ++i)
            out[i] = fRecent[(fNextIncident + i) % kRecentHolds];
    }

    uint64_t take(const void *owner, Time now)
    {
        if (owner)
            for (Entry &entry : fEntries)
                if (!entry.ticket) {
                    for (Entry &earlier : fEntries)
                        if (earlier.ticket && earlier.owner == owner && !earlier.nextTakenAt &&
                            earlier.takenAt.continuous < now.continuous)
                            earlier.nextTakenAt = now.continuous;
                    entry = {fNext++, owner, now};
                    ++stats.taken;
                    return entry.ticket;
                }
        ++stats.refused;
        return 0;
    }

    bool end(const void *owner, uint64_t ticket, uint64_t endedAbsolute = 0)
    {
        Entry *found = nullptr;
        if (ticket)
            for (Entry &entry : fEntries)
                if (entry.ticket == ticket && entry.owner == owner)
                    found = &entry;
        if (!found) {
            ++stats.strays;
            record({.ticket = ticket, .endedAbsolute = endedAbsolute, .kind = Incident::Kind::stray});
            return false;
        }
        ++stats.ended;
        if (found->stale) {
            ++stats.late;   // the stalled frame reached the ring: its fence covers later checks
            recordEnd(ticket, endedAbsolute);
        }
        *found = {};
        return true;
    }

    // The frame of the hold failed (lowering, allocation or submission error after the caller returned): resolve the hold once and
    // drop the swaps it covers - submitted from its take up to the owner's next hold (later frames, covered by their own holds), or
    // up to now without one. The caller serializes failures through finishFailure(), after settling both display queues.
    bool fail(const void *owner, uint64_t ticket, Time now)
    {
        Entry *found = nullptr;
        if (ticket)
            for (Entry &entry : fEntries)
                if (entry.ticket == ticket && entry.owner == owner)
                    found = &entry;
        if (!found) {
            ++stats.strays;
            record({.ticket = ticket, .endedAbsolute = now.absolute, .kind = Incident::Kind::stray});
            return false;
        }
        if (found->stale)
            recordEnd(ticket, now.absolute);
        const uint64_t takenAt = found->takenAt.continuous;
        uint64_t until = now.continuous > takenAt ? now.continuous + 1 : takenAt + 1;
        if (found->nextTakenAt && found->nextTakenAt < until)
            until = found->nextTakenAt;
        fFailure = {takenAt, until};
        *found = {};
        ++stats.failed;
        return true;
    }

    Failure failure() const { return fFailure; }
    void finishFailure() { fFailure = {}; }

    // An NGP_METHOD_HOLD end as received: a plain ticket ends the hold, one with kFailedEnd fails it.
    bool finish(const void *owner, uint64_t wire, Time now)
    {
        return wire & kFailedEnd ? fail(owner, wire & ~kFailedEnd, now) : end(owner, wire, now.absolute);
    }

    unsigned drop(const void *owner)
    {
        unsigned dropped = 0;
        for (Entry &entry : fEntries)
            if (entry.ticket && entry.owner == owner) {
                entry = {};
                ++dropped;
            }
        stats.dropped += dropped;
        return dropped;
    }

    // The newest and the oldest hold a swap still waits for (0: none); an expired one only drops its swaps.
    uint64_t newest() const
    {
        uint64_t ticket = 0;
        for (const Entry &entry : fEntries)
            if (entry.ticket > ticket && !entry.stale)
                ticket = entry.ticket;
        return ticket;
    }
    uint64_t oldest() const
    {
        uint64_t ticket = 0;
        for (const Entry &entry : fEntries)
            if (entry.ticket && !entry.stale && (!ticket || entry.ticket < ticket))
                ticket = entry.ticket;
        return ticket;
    }

    unsigned outstanding() const
    {
        unsigned count = 0;
        for (const Entry &entry : fEntries)
            count += entry.ticket != 0;
        return count;
    }

    // go: program it; wait: keep it queued; expired: drop it (a hold covering it expired before its frame reached the ring).
    Verdict check(uint64_t submittedAt, Time now, uint64_t guard, uint32_t swapID = 0)
    {
        const uint64_t before = submittedAt && submittedAt <= now.continuous ? submittedAt : now.continuous;
        if (fFailure.covers(submittedAt))
            return Verdict::expired;
        bool wait = false, expired = false;
        for (Entry &entry : fEntries) {
            if (!entry.ticket || entry.takenAt.continuous > before)
                continue;   // free, or taken after the swap was submitted (the next frame's): not this swap's
            // The caller may have sampled now just before another thread took the hold.
            const uint64_t age = now.absolute >= entry.takenAt.absolute ? now.absolute - entry.takenAt.absolute : 0;
            if (!entry.stale && age >= guard) {
                entry.stale = true;
                ++stats.expired;
                record({entry.ticket, entry.takenAt, now, submittedAt, guard, 0, swapID, Incident::Kind::expired});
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
