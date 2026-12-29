// SPDX-License-Identifier: GPL-2.0-or-later
// Run the composer's actual gate hooks against synchronous family doubles.
#include "GopSwapAccounting.h"
#include "GopFrameInfo.h"
#include "SwapChainTimeline.h"
#include <cassert>
#include <cstdio>
#include <string>

using IOReturn = int;
constexpr int kIOReturnSuccess = 0;
struct IOMFBSwapIORequest {
    unsigned id;
    IOMFBSwapIORequest *next;
};
struct IOMFBSwapIORequestHeadName {};
using IOMFBSwapCompletionState = unsigned;
constexpr auto kSwapNext = &IOMFBSwapIORequest::next;
constexpr auto kSwapID = &IOMFBSwapIORequest::id;
static int threadToken;
static const void *current_thread() { return &threadToken; }
static uint64_t mach_absolute_time() { return 10; }
static bool locked;
static void IOLockLock(int) { assert(!locked); locked = true; }
static void IOLockUnlock(int) { assert(locked); locked = false; }
static std::string logLines;
#define GOPLOG(...) do { \
    assert(!locked); char line[256]; \
    int length = std::snprintf(line, sizeof line, "NativeGopDisplay-ext: " __VA_ARGS__); \
    assert(length > 0 && size_t(length) < sizeof line); logLines += line; \
} while (false)

struct IOMobileFramebufferLegacy {
    IOMFBSwapIORequest *head = nullptr, *current = nullptr;
    unsigned releases = 0, wakes = 0, boolCalls = 0;
    bool early = false;
    virtual IOReturn swap_cancel(unsigned id)
    {
        if (!head || head->id != id) return -7;
        return abort_swap_gated(head, nullptr, 8);
    }
    virtual IOReturn swap_cancel_all(unsigned long long)
    {
        while (head) abort_swap_gated(head, nullptr, 8);
        return 21;
    }
    virtual IOReturn abort_swap_gated(IOMFBSwapIORequest *swap, IOMFBSwapIORequestHeadName *, unsigned)
    {
        assert(swap && swap == head);
        head = head->next;
        ++releases;
        return -42;
    }
    virtual IOReturn dropSwap_gated(IOMFBSwapIORequest *swap, bool complete)
    {
        assert(swap && swap == head);
        ++boolCalls; // direct bool overload, no call to slot 416
        head = head->next;
        ++releases;
        return complete ? 13 : 14;
    }
    int dropObsoleteSwaps_gated()
    {
        assert(!abort_swap_gated(head, nullptr, 8));
        return early;
    }
    void dropNoOpSwaps_gated() { assert(dropSwap_gated(head, true) == 13); }
    void dropAbortedSwaps_gated(bool) { assert(!abort_swap_gated(head, nullptr, 8)); }
    void dropDummySwaps_gated() { assert(dropSwap_gated(head, false) == 14); }
};
#include "swap_accounting_aliases.inc"

struct NativeGopDisplay : IOMobileFramebufferLegacy {
    struct State : gopswap::SwapChainTimeline { gopaccount::Accounting accounting; } state, *fSwapTimeline = &state;
    uint64_t fSubmitted = 0;
    int fCopyLock = 0;
    gopframeinfo::Stats fFrameInfoStats;
    void swapChanged_gated(unsigned) { ++wakes; }
    bool clean_queue_gated();
    IOReturn verify_swap(IOMFBSwapIORequest *);
    IOReturn abort_swap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *, unsigned) override;
    IOReturn swap_cancel(GopCancelID) override;
    IOReturn swap_cancel_all(GopCancelCutoff) override;
    IOReturn dropSwap_gated(IOMFBSwapIORequest *, bool) override;
    void report()
    {
#include "swap_accounting_log.inc"
    }
};
constexpr auto kCurrentSwap = &NativeGopDisplay::current;
constexpr auto kSwapQueueFirst = &NativeGopDisplay::head;
template<class T, class C, class B> T &at(C *object, T B::*field) { return object->*field; }
#include "swap_accounting_gate.inc"

int main()
{
    NativeGopDisplay d;
    auto &a = d.state.accounting;
    IOMFBSwapIORequest requests[9]{};
    for (unsigned i = 9; i--;) {
        requests[i] = {i, d.head};
        d.head = &requests[i];
        assert(d.verify_swap(d.head) == 1);
    }
    assert(d.clean_queue_gated() && d.head->id == 4);
    d.early = true;
    assert(!d.clean_queue_gated() && d.head->id == 5);
    assert(a.queue.path == gopaccount::Path::ordinary);
    assert(d.swap_cancel(0) == -7 && d.swap_cancel(5) == 0);
    assert(!d.abort_swap_gated(d.head, nullptr, 6));
    assert(d.swap_cancel_all(100) == 21);
    assert(d.releases == 9 && d.wakes == 9 && d.boolCalls == 2);
    assert(!a.pending() && a.accounted() == d.fSubmitted && a.queue.family.total() == 9);
    d.report();
    assert(logLines.find("driver=0 family=9") != std::string::npos);
    assert(logLines.find("obsolete=2 noop=1 marked=1 dummy=1 clear=0") != std::string::npos);
    assert(logLines.find("cancel=3 abort=0 expiry=1 reject=0 cancel_calls=3") != std::string::npos);
    assert(!locked && a.delivery.start == 10);
    std::puts("wiring: 9 verified, 9 released, 9 wakes, 2 direct bool drops, 0 outstanding");
}
