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
class Queue {
    const void *live[64] = {};
    unsigned used = 0;
public:
    Cancels cancels;
    Drops family;
    Path path = Path::ordinary;
    uint64_t driver = 0, untracked = 0;
    unsigned pending() const { return used; }

    void verify(const void *request)
    {
        if (!request || used == sizeof live / sizeof *live)
            ++untracked;
        else
            live[used++] = request;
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

} // namespace gopaccount
