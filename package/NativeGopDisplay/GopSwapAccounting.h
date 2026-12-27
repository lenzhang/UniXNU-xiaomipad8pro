// SPDX-License-Identifier: GPL-2.0-or-later
// Origin: UniXNU-piano, NativeGopDisplay. Per-head diagnostics only.
// Legacy "shown" is base PROGRAM, "dropped" is local drops. Neither is a
// partition of submitted swaps. The counters below follow each verification
// until a terminal path or transfer to the worker. No surface references.
#pragma once
#include <stdint.h>

namespace gopaccount {

struct Drops {
    uint64_t obsolete = 0, noop = 0, dummy = 0, marked = 0;
    uint64_t cancel = 0, abort = 0, expiry = 0, reject = 0, clear = 0, other = 0;
    uint64_t total() const
    {
        return obsolete + noop + dummy + marked + cancel + abort + expiry + reject + clear + other;
    }
};

enum class Path { ordinary, obsolete, noop, marked, dummy };

// The cancel selectors enter the family gate themselves. Only a synchronous
// abort on that caller can be attributed to the selector. Never wait for a
// concurrent caller, or guess that every state 8 is a cancellation.
class Cancels {
    const void *caller = nullptr;
    uint64_t calls = 0, overlaps = 0;
public:
    template<class Action> auto observe(const void *thread, Action action)
    {
        __atomic_fetch_add(&calls, 1, __ATOMIC_RELAXED);
        const void *empty = nullptr;
        const bool owner = __atomic_compare_exchange_n(&caller, &empty, thread, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        if (!owner)
            __atomic_fetch_add(&overlaps, 1, __ATOMIC_RELAXED);
        const auto result = action();
        if (owner)
            __atomic_store_n(&caller, nullptr, __ATOMIC_RELEASE);
        return result;
    }
    bool owns(const void *thread) const { return thread && thread == __atomic_load_n(&caller, __ATOMIC_ACQUIRE); }
    uint64_t requests() const { return __atomic_load_n(&calls, __ATOMIC_RELAXED); }
    uint64_t overlap() const { return __atomic_load_n(&overlaps, __ATOMIC_RELAXED); }
};

// Family gate. Identity is the live request, never a high-water swap ID.
// Bound diagnostic storage only. A missed sample is explicit and never
// displaces a live sample or changes queue admission. No pointers are logged.
struct Queue {
    const void *live[64] = {};
    unsigned used = 0;
    Cancels cancels;
    Drops family;
    Path path = Path::ordinary;
    uint64_t driver = 0, untracked = 0, dpBase = 0;
    unsigned pending() const { return used; }

    void verify(const void *request)
    {
        // A reused address with a missing terminal observation must not
        // leave an old token available to the new request's nested notify.
        if (request && take(request)) ++untracked;
        if (!request || used == sizeof live / sizeof *live) ++untracked;
        else live[used++] = request;
    }
    bool take(const void *request)
    {
        for (unsigned i = 0; i < used; ++i) {
            if (live[i] == request) {
                live[i] = live[--used];
                live[used] = nullptr;
                return true;
            }
        }
        return false; // pre-verification cleanup, synthetic request, or already accounted
    }
    void confirmed(const void *request) { dpBase += take(request); }
    void local(const void *request) { driver += take(request); }
    void clear(const void *request) { family.clear += take(request); }

    void drop(const void *request)
    {
        if (!take(request)) return;
        if (path == Path::noop) ++family.noop;
        else if (path == Path::dummy) ++family.dummy;
        else ++family.other;
    }
    void aborted(const void *request, unsigned state, const void *thread)
    {
        if (!take(request)) return;
        if (state == 6) ++family.expiry;
        else if (state == 0) ++family.reject;
        else if (path == Path::obsolete) ++family.obsolete;
        else if (state == 8 && cancels.owns(thread)) ++family.cancel;
        else if (path == Path::marked) ++family.marked; // deferred cancel OR client teardown
        else ++family.abort;
    }
};

// One worker job may represent a base request and a *separate* move.
// A base request carrying its own cursor changes still contributes only one.
struct Outcomes {
    uint64_t base = 0, cursor = 0, folded = 0, other = 0;
    uint64_t replaced = 0, undrawn = 0, discarded = 0;
    uint64_t total() const { return base + cursor + folded + other + replaced + undrawn + discarded; }
};

// Mirror the existing slot, worker and fence lane under fCopyLock. No job
// references or serial comparisons. A retry keeps the same drawing tokens.
// 'separate' is worker-private, including while releaseHeldCursor runs
// outside the lock. Snapshots never read it.
struct Work {
    struct Tokens {
        bool base = false, cursor = false;
        unsigned count() const { return unsigned(base) + unsigned(cursor); }
    } waiting, drawing;
    bool fence = false;
    bool separate = false;
    Outcomes done;

    void endCursor(bool combined, bool shown)
    {
        if (drawing.cursor) {
            if (separate || (!combined && shown)) ++done.cursor;
            else if (combined) ++done.folded;
            else ++done.undrawn;
        }
        separate = false;
        drawing.cursor = false;
    }
    unsigned pending() const { return waiting.count() + drawing.count() + unsigned(fence); }

    // Called once at admission, including a stale move stripped before job
    // construction. A newer cursor supersedes the pending position. A base
    // without a cursor change can carry the old position to a separate flush.
    void replacePosition()
    {
        done.folded += waiting.cursor;
        waiting.cursor = false;
    }
    void admit(bool tracked, bool base, bool cursorOnly, bool overlayChanged, bool hadJob, bool baseOff = false)
    {
        if (hadJob && overlayChanged)
            replacePosition();
        if (hadJob && (base || baseOff) && waiting.base) {
            ++done.replaced;
            waiting.base = false;
        }
        if (!tracked) return;
        if (base && hadJob) waiting.base = true;
        else if (cursorOnly && hadJob) waiting.cursor = true;
        else if (cursorOnly) ++done.folded;
        else ++done.other;
    }
    void begin()
    {
        drawing = waiting;
        waiting = {};
        separate = false;
    }
    void move(bool tracked, bool stale)
    {
        if (stale) {
            done.folded += tracked;
            return;
        }
        done.folded += fence;
        fence = tracked;
    }
    void takeMove()
    {
        endCursor(true, false);
        drawing.cursor = fence;
        fence = false;
    }
    void invalidateMove()
    {
        done.discarded += fence;
        fence = false;
    }
    void cursorPresented() { separate = true; }
    void finish(bool shown)
    {
        if (drawing.base) {
            if (shown) ++done.base;
            else ++done.undrawn; // no observed show on this job, a refresh may recover
        }
        endCursor(drawing.base && shown, shown);
        drawing = {};
    }
    void discardWaiting()
    {
        done.discarded += waiting.count();
        waiting = {};
    }
    void discardDrawing()
    {
        if (separate && drawing.cursor) endCursor(false, true);
        done.discarded += drawing.count();
        drawing = {};
        separate = false;
    }
};

// Send attempts describe the notification channel only. Use the first
// verify as the epoch, including if the first successful send comes late.
struct Delivery {
    uint64_t start = 0, firstOK = 0, lastErrorUs = 0, late = 0;
    void sent(uint64_t packet, bool success, uint64_t elapsedNs)
    {
        if (success) {
            if (!firstOK) firstOK = packet;
        } else {
            lastErrorUs = elapsedNs / 1000;
            late += elapsedNs > 3000000000ULL;
        }
    }
};

struct Accounting {
    Delivery delivery;
    Queue queue;
    Work work;
    bool cursorOnly = false; // family gate, before stale filtering
    template<class Change>
    void admit(const void *request, const Change &change, bool hadJob, bool waitForHead)
    {
        // A physical head confirms its generation later in finishWaitingSwap.
        const bool tracked = !(waitForHead && change.base) && queue.take(request);
        work.admit(tracked, change.base, cursorOnly, change.overlay, hadJob, change.baseOff);
    }
    uint64_t pending() const { return queue.pending() + work.pending(); }
    uint64_t accounted() const
    {
        return pending() + work.done.total() + queue.dpBase + queue.driver + queue.family.total() + queue.untracked;
    }
};

} // namespace gopaccount
