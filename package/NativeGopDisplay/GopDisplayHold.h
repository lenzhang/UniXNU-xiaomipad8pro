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
//   time is outstanding. A hold older than guard (the GPU fence wait's hang guard) is expired and removed: a scheduler that never
//   answers may hold the display no longer than a GPU that never retires a fence.
#pragma once

#include <stdint.h>

namespace gophold {

constexpr unsigned kSlots = 8;

enum class Verdict : uint8_t { go, wait, expired };

struct Stats {
    uint64_t taken = 0, ended = 0, refused = 0, strays = 0, dropped = 0, expired = 0;
};

class Table {
    struct Entry {
        uint64_t ticket = 0;   // 0: free
        const void *owner = nullptr;
        uint64_t takenAt = 0;
    };
    Entry fEntries[kSlots] = {};
    uint64_t fNext = 1;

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
        if (ticket)
            for (Entry &entry : fEntries)
                if (entry.ticket == ticket && entry.owner == owner) {
                    entry = {};
                    ++stats.ended;
                    return true;
                }
        ++stats.strays;
        return false;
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

    unsigned outstanding() const
    {
        unsigned count = 0;
        for (const Entry &entry : fEntries)
            count += entry.ticket != 0;
        return count;
    }

    Verdict check(uint64_t submittedAt, uint64_t now, uint64_t guard)
    {
        const uint64_t before = submittedAt && submittedAt <= now ? submittedAt : now;
        bool wait = false, expired = false;
        for (Entry &entry : fEntries) {
            if (!entry.ticket || entry.takenAt > before)
                continue;   // free, or taken after the swap was submitted (the next frame's): not this swap's
            if (now - entry.takenAt >= guard) {
                entry = {};
                ++stats.expired;
                expired = true;
                continue;
            }
            wait = true;
        }
        return wait ? Verdict::wait : expired ? Verdict::expired : Verdict::go;
    }
};

}  // namespace gophold
