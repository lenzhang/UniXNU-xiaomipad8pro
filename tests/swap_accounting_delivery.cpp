// SPDX-License-Identifier: GPL-2.0-or-later
// Host double for the production notification method. No client or port.
#include "GopFrameInfo.h"
#include "GopSwapAccounting.h"
#include <cassert>
#include <cstdio>

using IOReturn = int;
using io_user_reference_t = uint64_t;
constexpr int kIOReturnOffline = -1, kIOReturnSuccess = 0;
constexpr int kIOUserNotifyOptionCanDrop = 1;
struct IOMFBNotifyRequest {
    uint32_t mask = 3;
    uint64_t lastTime = 0, reference = 8;
};
constexpr auto kNotifyMask = &IOMFBNotifyRequest::mask;
constexpr auto kNotifyLastTime = &IOMFBNotifyRequest::lastTime;
constexpr auto kNotifyAsyncReference = &IOMFBNotifyRequest::reference;
template<class T> T &at(IOMFBNotifyRequest *r, T IOMFBNotifyRequest::*field) { return r->*field; }
struct SwapInfoBlob { uint32_t swapID; uint64_t words[5]; };
static uint64_t now;
[[maybe_unused]] static uint64_t mach_absolute_time() { return now; }
[[maybe_unused]] static void absolutetime_to_nanoseconds(uint64_t elapsed, uint64_t *ns) { *ns = elapsed; }
static void IOLog(const char *, ...) { assert(false); }

struct NativeGopDisplay {
    using SwapInfo = SwapInfoBlob;
    bool presentationOnline() const { return true; }
    bool fFrameInfoMode = true, fRelbufInfo = true;
    gopframeinfo::Stats fFrameInfoStats;
    struct State { gopaccount::Accounting accounting; } state, *fSwapTimeline = &state;
    unsigned queued = 0, room = 0;
    bool reading = false;

    IOReturn userClientSendAsyncResult(uint64_t *, int, uint64_t *args, unsigned count, int options)
    {
        assert(options == kIOUserNotifyOptionCanDrop && count == 6 && args[0] == (3 | gopframeinfo::kSplit));
        if (reading) queued = 0;
        if (queued == room) return -8;
        ++queued;
        return 0;
    }
    IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *);
};
#include "swap_accounting_notify.inc"

static void replay(unsigned packets, unsigned errors)
{
    NativeGopDisplay display;
    auto &a = display.state.accounting;
    auto &f = display.fFrameInfoStats;
    IOMFBNotifyRequest request;
    display.room = packets - errors;
    a.delivery.start = now = 100;
    SwapInfoBlob blob{};
    auto present = [&](uint64_t elapsed) {
        now = a.delivery.start + elapsed;
        ++blob.swapID;
        blob.words[0] = now;
        a.queue.verify(&blob);
        a.work.admit(a.queue.take(&blob), true, false, false, true);
        a.work.begin();
        a.work.finish(true);
        const int status = display.do_swap_info_notify_gated(&request, &blob);
        assert(a.accounted() == blob.swapID && a.work.done.base == blob.swapID && !a.queue.family.total());
        return status;
    };
    for (unsigned i = 1; i <= packets; ++i) {
        const int result = present(i * 18000000ULL);
        assert(result == (i > display.room ? -8 : 0));
    }
    assert(f.packets == packets && f.sendErrors == errors);
    display.reading = true;
    assert(!present(60000000000ULL) && !present(600000000000ULL));
    assert(f.sendErrors == errors && f.packets == packets + 2);
    assert(!display.do_swap_info_notify_gated(&request, &blob) && f.notAdvancing == 1);
    request.reference = 3;
    assert(!present(601000000000ULL) && f.noPort == 1 && f.packets == packets + 2);
    request.reference = 8;
    assert(!a.delivery.late);
    display.reading = false;
    display.queued = display.room;
    assert(present(602000000000ULL) == -8 && f.sendErrors == errors + 1);
    assert(!a.work.done.undrawn && !a.queue.driver && !a.pending());
#ifdef ACCOUNTING_WIRED
    assert(a.delivery.firstOK == 1 && a.delivery.late == 1 && a.delivery.lastErrorUs == 602000000);
#endif
    std::printf("send: %u/%u early errors, flat to 600s, 1 late error, zero lost frames\n", errors, packets);
}

int main()
{
    replay(104, 26);
    replay(136, 56);
    replay(125, 0);
    gopaccount::Delivery delivery;
    delivery.sent(1, false, 3000000000ULL);
    assert(!delivery.late && !delivery.firstOK);
    delivery.sent(2, false, 3000000001ULL);
    delivery.sent(3, true, 0);
    assert(delivery.late == 1 && delivery.firstOK == 3);
}
