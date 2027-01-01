// SPDX-License-Identifier: GPL-2.0-or-later
// The frame timeline has each wait with its answer, from the panel alone.
static void testSwapWaitTimeline()
{
    static unsigned waits;
    waits = 0;
    goptrace::sink = [](uint64_t time, uint32_t kind, uint32_t a, uint32_t b, uint32_t c) {
        assert(!time && kind == kPianoTraceSwapWait && a == 7 && b == uint32_t(kIOReturnSuccess) && c == (7u | 8u << 24));
        ++waits;
    };
    for (bool external : {false, true}) {
        NativeGopDisplay display;
        display.fExternal = external;
        display.familyResult = kIOReturnSuccess;   // the family answers an external display's wait
        display.timeline.noteSubmit(7);
        display.timeline.noteComplete(7);
        display.lastCompleted = 7;
        assert(!display.swap_wait(nullptr, 7, 8, 0));
    }
    assert(waits == 1);
    goptrace::sink = nullptr;
}

static void testExpiredHoldReleasesBuffer()
{
    NativeGopDisplay display;
    display.fFrameInfoMode = display.fRelbufInfo = true;
    IOMFBSwapIORequest expired{2};
    gophold::holds = {};
    const auto hold = gophold::holds.take(&display, 100);
    display.fSubmitTimes.record(expired.id, expired.submittedAt = 150);
    display.queue = &expired;
    nowAbs = 1000100;
    assert(display.holdDefers(&expired) == gophold::Verdict::expired);
    assert(expired.surfaceReleases == 1 && expired.requestReleases == 1 && !display.queue && !display.current);
    assert(display.releases.size() == 1 && display.releases[0].id == 2);
    assert(display.releases[0].firstTime == nowAbs && display.releases[0].secondTime == nowAbs);
    assert(display.presented.empty());
    assert(gophold::holds.end(&display, hold));   // no replacement swap is needed for the release
    assert(expired.surfaceReleases == 1 && expired.requestReleases == 1 && display.releases.size() == 1);

    IOMFBSwapIORequest latched{3};
    display.current = &latched;
    display.fFrameInfoPending = {3, 200, 201};
    display.completeDisplaySwap_gated(&latched);
    assert(latched.surfaceReleases == 1 && display.releases.size() == 2);
    assert(display.releases[1].id == 3 && display.releases[1].firstTime == 201 && display.releases[1].secondTime == 201);
    assert(display.presented.size() == 1 && display.presented[0].id == 3 && display.presented[0].words[0] == 200);
}

static void testExpiredHoldDoesNotRetireScannedSurface()
{
    NativeGopDisplay display;
    display.fFrameInfoMode = display.fRelbufInfo = true;
    display.lastCompleted = display.shownID = 1;   // surface A is still being scanned
    display.timeline.noteComplete(1);
    display.timeline.noteSubmit(2);
    display.timeline.noteSubmit(3);
    IOMFBSwapIORequest expired{2}, replacement{3};
    expired.next = &replacement;
    display.queue = &expired;
    gophold::holds = {};
    assert(gophold::holds.take(&display, 100));
    display.fSubmitTimes.record(expired.id, expired.submittedAt = 150);
    nowAbs = 1000100;
    assert(display.holdDefers(&expired) == gophold::Verdict::expired);
    assert(display.queue == &replacement && display.shownID == 1);
    assert(display.lastCompleted == 1 && display.timeline.completedSwapID == 1);
    assert(display.timeline.isAborted(2) && display.gate.wakes == 1);
    constexpr uint32_t poll = gopswap::kSwapWaitNonBlocking | gopswap::kSwapWaitCompleted;
    assert(display.swap_wait(nullptr, 2, poll, 0) == kIOReturnBusy);
    assert(display.releases.size() == 1 && display.releases[0].id == 2 && expired.surfaceReleases == 1);

    display.current = display.queue;
    display.queue = nullptr;
    assert(display.swap_wait(nullptr, 2, poll, 0) == kIOReturnBusy);
    display.completeDisplaySwap_gated(&replacement);
    assert(display.lastCompleted == 3 && display.shownID == 3);
    assert(display.swap_wait(nullptr, 2, poll, 0) == kIOReturnSuccess);
}

static void testMissingDiagnosticTimestamp(uint64_t offset)
{
    constexpr uint64_t us = 1000;
    for (bool delayed : {false, true}) {
        NativeGopDisplay display;
        gophold::holds = {};
        IOMFBSwapIORequest stale{2}, fresh{3};
        // Simulate a missed diagnostic record. The family still stamps the queued request.
        continuousOffset = offset;
        const auto stalled = gophold::holds.take(&display, {continuousOffset + 100 * us, 100 * us});
        assert(stalled);
        display.queue = &stale;
        stale.submittedAt = continuousOffset + 150 * us;
        assert(display.fSubmitTimes.peek(stale.id) == 0);
        if (delayed) {
            nowAbs = 12100 * us;
            display.observeTickets();   // expires the swap, even after many guards
            assert(gophold::holds.stale() == 1 && gophold::holds.outstanding() == 1);
        } else {
            const uint64_t later = gophold::holds.take(&display, {continuousOffset + 200 * us, 200 * us});
            assert(later);
            nowAbs = 1100 * us;
            display.observeTickets();   // first hold goes stale, later hold is still active
            assert(gophold::holds.stats.expired == 1);
            nowAbs = 1101 * us;
            assert(gophold::holds.end(&display, later) && gophold::holds.stale() == 1);
        }
        ++nowAbs;
        display.observeTickets();
        assert(display.fenceReads == 0 && display.fTickets.live() == 0);
        assert(display.holdDefers(&stale) == gophold::Verdict::expired);
        assert(!display.queue && stale.surfaceReleases == 1 && stale.requestReleases == 1);

        IOMFBSwapIORequest retry{4};
        retry.submittedAt = mach_continuous_time();
        display.queue = &retry;
        display.observeTickets();
        assert(display.fenceReads == 0 && display.holdDefers(&retry) == gophold::Verdict::expired);
        assert(retry.surfaceReleases == 1 && retry.requestReleases == 1);
        assert(gophold::holds.end(&display, stalled) && gophold::holds.stats.late == 1);

        ++nowAbs;
        fresh.submittedAt = mach_continuous_time();
        display.queue = &fresh;
        display.observeTickets();
        assert(display.fenceReads == 1 && display.fTickets.find(&fresh, fresh.id));
        assert(display.holdDefers(&fresh) == gophold::Verdict::go);
    }
    continuousOffset = 0;
}

static void testHoldGuardUsesAwakeTime()
{
    NativeGopDisplay display;
    gophold::holds = {};
    assert(gophold::holds.take(&display, 100));
    IOMFBSwapIORequest swap{2};
    swap.submittedAt = 150;
    display.queue = &swap;
    continuousOffset = 9000000;   // suspended since submission
    nowAbs = 200;
    assert(display.holdDefers(&swap) == gophold::Verdict::wait);
    assert(display.queue == &swap && gophold::holds.stats.expired == 0);
    nowAbs = 1000100;
    assert(display.holdDefers(&swap) == gophold::Verdict::expired);
    assert(!display.queue && gophold::holds.stats.expired == 1);
    continuousOffset = 0;
}

static void testFailedHoldDropsBothQueues()
{
    NativeGopDisplay display;
    display.fFrameInfoMode = display.fRelbufInfo = true;
    display.lastCompleted = display.shownID = 1;
    IOMFBSwapIORequest current{2}, earlier{3}, failedReady{4}, good{5}, failedFence{6}, unsubmitted{7};
    display.current = &current;
    display.queue = &earlier;
    display.fence = &failedFence;
    earlier.submittedAt = 99;
    earlier.next = &failedReady;
    failedReady.submittedAt = 110;
    failedReady.next = &good;
    good.submittedAt = 129;
    failedFence.submittedAt = 120;
    failedFence.next = &unsubmitted;
    gophold::holds = {};
    for (uint64_t from = 100; from <= 500; from += 100) {
        auto ticket = gophold::holds.take(&display, from);
        assert(ticket && gophold::holds.finish(&display, ticket | gophold::kFailedEnd, from + 20));
        nowAbs = 10000000;  // the display's normal queue processing has been paused
        const auto failure = gophold::holds.failure();
        display.dropFailedSwaps_gated(failure);
        display.dropFailedSwaps_gated(failure);
        gophold::holds.finishFailure();
    }
    assert(display.current == &current && display.lastCompleted == 1 && display.presented.empty());
    assert(display.queue == &earlier && earlier.next == &good && display.fence == &unsubmitted);
    assert(earlier.surfaceReleases == 0 && good.surfaceReleases == 0 && unsubmitted.surfaceReleases == 0);
    assert(display.releases.size() == 2 && display.releases[0].id == 4 && display.releases[1].id == 6);
    assert(failedReady.surfaceReleases == 1 && failedReady.requestReleases == 1);
    assert(failedFence.surfaceReleases == 1 && failedFence.requestReleases == 1);
}

static void testFailedHoldUsesFamilyTimestamp()
{
    NativeGopDisplay display;
    gophold::holds = {};
    const auto failed = gophold::holds.take(&display, 100);
    assert(failed && gophold::holds.finish(&display, failed | gophold::kFailedEnd, 200));
    nowAbs = 250;
    continuousOffset = 9000000;

    IOMFBSwapIORequest covered{2};
    covered.submittedAt = 200;
    display.queue = &covered;
    assert(display.fSubmitTimes.peek(covered.id) == 0);
    display.observeTickets();
    assert(display.fenceReads == 0 && display.fTickets.live() == 0);
    assert(display.holdDefers(&covered) == gophold::Verdict::expired);
    assert(!display.queue && covered.surfaceReleases == 1 && covered.requestReleases == 1);

    IOMFBSwapIORequest subsequent{3};
    subsequent.submittedAt = 201;
    display.queue = &subsequent;
    display.observeTickets();
    assert(display.fenceReads == 1 && display.fTickets.find(&subsequent, subsequent.id));
    assert(display.holdDefers(&subsequent) == gophold::Verdict::go);
    gophold::holds.finishFailure();
    continuousOffset = 0;
}

// The family's callers (swap_cancel, swap_cancel_all, a closing client, obsolete and aborted drops, a failed fence) abort through the
// override and ignore its result. Each abort is recorded and wakes the waiters, whatever the family left in the return register.
static void testAbortOrder()
{
    constexpr uint32_t poll = gopswap::kSwapWaitNonBlocking | gopswap::kSwapWaitCompleted;
    constexpr uint32_t block = gopswap::kSwapWaitCompleted;
    const auto start = [](NativeGopDisplay &d, IOMFBSwapIORequest &running, IOMFBSwapIORequest &tail) {
        d.lastCompleted = 50;
        d.timeline.noteSubmit(50);
        d.timeline.noteComplete(50);
        d.timeline.noteSubmit(running.id);
        d.timeline.noteSubmit(tail.id);
        d.current = &running;
        d.queue = &tail;
    };
    {
        // The newest swap aborted behind the current one, nothing after it: its wait ends when the current swap completes, as idle.
        NativeGopDisplay d;
        IOMFBSwapIORequest running{51}, tail{52};
        start(d, running, tail);
        d.gate.onSleep = [](OSObject *o) {
            auto &g = *static_cast<NativeGopDisplay *>(o);
            if (g.gate.sleeps == 1) {
                const int wakes = g.gate.wakes;
                const IOReturn status = g.abort_swap_gated(g.queue, reinterpret_cast<IOMFBSwapIORequestHeadName *>(&g.queue), 8);
                if (g.gate.wakes == wakes || !g.timeline.isAborted(52))
                    std::fprintf(stderr, "abort of a queued swap: status=%#x recorded=%d wakes=%d\n", static_cast<unsigned>(status),
                                 g.timeline.isAborted(52), g.gate.wakes - wakes);
                assert(status == kIOReturnSuccess && g.gate.wakes == wakes + 1 && g.timeline.isAborted(52) && !g.queue);
                assert(g.swap_wait(nullptr, 52, poll, 0) == kIOReturnBusy);   // 51 is still in flight: not answered at the abort
                return;
            }
            g.lastCompleted = 51;
            assert(!g.swap_complete_gated());
        };
        assert(!d.swap_wait(nullptr, 52, block, 0) && d.gate.sleeps == 2);
        assert(d.timeline.completedSwapID == 51 && !d.timeline.timeouts && tail.surfaceReleases == 1);   // 52 was not shown

        // The last swap in flight aborted while its waiter sleeps: the abort itself ends the wait, not the 25 ms budget.
        IOMFBSwapIORequest last{53};
        d.timeline.noteSubmit(53);
        d.fence = &last;
        d.gate.sleeps = 0;
        d.gate.onSleep = [](OSObject *o) {
            auto &g = *static_cast<NativeGopDisplay *>(o);
            const int wakes = g.gate.wakes;
            assert(!g.abort_swap_gated(g.fence, nullptr, 8) && g.gate.wakes == wakes + 1);   // io_fence_notify_gated names no queue
        };
        assert(!d.swap_wait(nullptr, 53, block, 0) && d.gate.sleeps == 1 && !d.fence);
        assert(d.timeline.completedSwapID == 51 && !d.timeline.timeouts && !d.timeline.hasPendingBase());
    }
    {
        // A swap aborted behind the current one, then a later swap shown: Busy until that latch, not at the older swap's.
        NativeGopDisplay d;
        IOMFBSwapIORequest running{51}, tail{52}, later{54};
        start(d, running, tail);
        assert(!d.abort_swap_gated(&tail, nullptr, 8));
        d.timeline.noteSubmit(54);
        d.queue = &later;
        d.lastCompleted = 51;
        assert(!d.swap_complete_gated());
        assert(d.swap_wait(nullptr, 52, poll, 0) == kIOReturnBusy);
        d.current = &later;
        d.queue = nullptr;
        d.lastCompleted = 54;
        assert(!d.swap_complete_gated());
        assert(d.swap_wait(nullptr, 52, poll, 0) == kIOReturnSuccess && !d.timeline.isAborted(52));
    }
    {
        // Dark: the waiter of a swap aborted after the display went off wakes and is told Offline. After the wake nothing is in flight.
        NativeGopDisplay d;
        IOMFBSwapIORequest running{51}, tail{52};
        start(d, running, tail);
        d.current = nullptr;
        d.timeline.noteComplete(51);
        d.gate.onSleep = [](OSObject *o) {
            auto &g = *static_cast<NativeGopDisplay *>(o);
            g.powered = 0;
            g.fPowerPublishedOn = false;
            const int wakes = g.gate.wakes;
            assert(!g.abort_swap_gated(g.queue, nullptr, 8) && g.gate.wakes == wakes + 1);
        };
        assert(d.swap_wait(nullptr, 52, block, 0) == kIOReturnOffline && d.gate.sleeps == 1);
        assert(!d.timeline.completionVbl.left && !d.fVblankArmed);   // an abort starts no tick
        d.powered = 1;
        d.fPowerPublishedOn = true;
        assert(!d.swap_wait(nullptr, 52, block, 0) && d.gate.sleeps == 1 && d.timeline.completedSwapID == 51);
    }
    {
        // The current swap: no caller aborts it (they walk the two queues). The family would leave it current, and only its real
        // completion marks it shown.
        NativeGopDisplay d;
        IOMFBSwapIORequest running{51}, tail{52};
        start(d, running, tail);
        assert(!d.abort_swap_gated(&running, nullptr, 8) && d.current == &running && d.timeline.completedSwapID == 50);
        assert(d.swap_wait(nullptr, 51, poll, 0) == kIOReturnBusy);
        d.lastCompleted = 51;
        assert(!d.swap_complete_gated() && d.timeline.completedSwapID == 51 && !d.timeline.isAborted(51));
        assert(d.swap_wait(nullptr, 51, poll, 0) == kIOReturnSuccess);
    }
}

// W-570: the GPU's display lease has a surface wired and reads its pages. Nothing wired it for the swap that carries it, so a swap
// that is not shown gives back the swap's reference and fence alone. The old driver took the lease's wiring here, and the lookup
// below was "IOGMD: not wired for the IODMACommand".
static void testUnshownSwapKeepsOthersWiring()
{
    enum class Way { drop, clearUp, offline, shown };
    for (Way way : {Way::drop, Way::clearUp, Way::offline, Way::shown}) {
        NativeGopDisplay display;
        IOSurface leased, cursor, unused;
        IOFence fence;
        IOMFBSwapIORequest swap{5};
        swap.layers = 3;
        swap.surface[0] = &leased;
        swap.surface[1] = &cursor;
        swap.surface[2] = &unused;   // not a layer of this swap: the family leaves it, and so does the driver
        swap.layerFence[0] = &fence;
        display.queue = &swap;
        display.timeline.noteSubmit(5);
        display.online = way != Way::offline;

        assert(!leased.memory.prepare());   // the lease
        uint64_t length = 0;
        assert(leased.memory.getPhysicalSegment(0, &length, kIOMemoryMapperNone));
        if (way == Way::clearUp)
            display.clear_up_swap_queue_gated();
        else
            assert(!display.dropSwap_gated(&swap, way == Way::shown));
        assert(leased.memory.getPhysicalSegment(4096, &length, kIOMemoryMapperNone));
        assert(leased.memory.wiring.wired == 1 && !leased.deviceLocks && !cursor.deviceLocks && !unused.requestReleases);
        const unsigned returned = way != Way::shown;   // a shown swap's surfaces become the displayed ones
        assert(leased.requestReleases == returned && cursor.requestReleases == returned);
        assert(fence.completions == returned && fence.requestReleases == returned);
        assert(swap.requestReleases == 1 && !display.current && !display.timeline.showing);
    }
}

// A completed swap's surfaces stay in the request for the family to take over.
static void testCompletedSwapHandsItsSurfacesOver()
{
    NativeGopDisplay display;
    display.fFrameInfoMode = true;
    IOSurface surface;
    IOMFBSwapIORequest swap{6};
    swap.surface[0] = &surface;
    display.current = &swap;
    assert(!display.swap_complete_gated());
    assert(swap.surface[0] == &surface && !surface.requestReleases && !display.timeline.showing);
}

int main()
{
    testUnshownSwapKeepsOthersWiring();
    testCompletedSwapHandsItsSurfacesOver();
    // A later desktop crossing wrap cannot retire a different queued
    // desktop, even when the family exposes the newer last-completed ID.
    {
        NativeGopDisplay display;
        IOMFBSwapIORequest early{0xfffffffeu};
        display.queue = &early;
        display.timeline.noteSubmit(early.id);
        display.timeline.noteSubmit(0xffffffffu);
        display.timeline.noteSubmit(1);
        display.timeline.noteComplete(1);
        display.lastCompleted = 1;
        for (unsigned flags : {0u, 1u, 2u, 8u, 9u, 0x40u})
            assert(display.swap_wait(nullptr, early.id, gopswap::kSwapWaitNonBlocking | flags, 0) == kIOReturnBusy);
        for (unsigned id = 2; id <= 70; ++id)
            display.timeline.noteSubmit(id);
        assert(display.swap_wait(nullptr, early.id, gopswap::kSwapWaitNonBlocking, 0) == kIOReturnBusy);
    }
    testSwapWaitTimeline();
    testAbortOrder();
    testFailedHoldUsesFamilyTimestamp();
    testFailedHoldDropsBothQueues();
    testMissingDiagnosticTimestamp(0);
    testMissingDiagnosticTimestamp(9000000);
    testHoldGuardUsesAwakeTime();
    testExpiredHoldDoesNotRetireScannedSurface();
    testExpiredHoldReleasesBuffer();
    constexpr uint32_t highBit = 0x80000000u;
    const struct {
        uint32_t lastCompleted, swapID, options;
        bool heldByReader;
        IOReturn expected;
    } cases[] = {
        {10, 10, 0, false, kIOReturnSuccess},
        {10,  9, 1, false, kIOReturnSuccess},
        {10,  8, 2, false, kIOReturnSuccess},
        {10,  7, highBit | 2u, false, kIOReturnSuccess},
        { 1,  0xfffffffeu, 0, false, kIOReturnSuccess}, // retired across wrap
        {10,  9, 3, false, kIOReturnBusy},
        {10,  9, 4, false, kIOReturnBusy},
        {10,  9, highBit | 3u, false, kIOReturnBusy},
        {10, 11, highBit, false, kIOReturnBusy},
        {0xfffffffeu, 1, highBit, false, kIOReturnBusy}, // still pending across wrap
        { 0,  0, highBit | 2u, false, kIOReturnBusy},          // no completed swap
        {10,  9, highBit, true, kIOReturnBusy},     // a reader holds the completed job
    };

    for (const auto &test : cases) {
        NativeGopDisplay display;
        IOMFBSwapIORequest queued{test.swapID};
        display.queue=&queued;
        display.timeline.noteSubmit(test.swapID);
        display.lastCompleted = test.lastCompleted;
        if (test.heldByReader) {
            display.queue = nullptr;
            auto &flight = display.timeline.flight;
            ++flight.readers;
            flight.push(&queued, test.swapID, 1, 0, false, {}, 0);
            flight.finish(1, {true, 20, 20, 0});
            decltype(display.timeline.flight)::Entry entry;
            assert(!flight.popDone(entry));
        } else if (test.lastCompleted && gopswap::seqAtLeast(test.lastCompleted, test.swapID)) {
            display.queue = nullptr;
            display.timeline.noteFinished(test.swapID);
        }
        const IOReturn result = display.swap_wait(nullptr, test.swapID, test.options, 0);
        if (result != test.expected) {
            std::fprintf(stderr, "swap_wait: last=%u swap=%u options=%#x reader=%d returned %d, expected %d\n",
                         test.lastCompleted, test.swapID, test.options, test.heldByReader, result, test.expected);
            return 1;
        }
        assert(display.fWaitReleased == (test.expected == kIOReturnSuccess ? 1u : 0u));
    }
    NativeGopDisplay d;
    IOMFBSwapIORequest fence{11};
    d.lastCompleted=10;
    d.timeline.noteComplete(10);
    d.fence=&fence;
    d.timeline.noteSubmit(11);
    assert(d.swap_wait(nullptr,11,highBit|8,0)==kIOReturnBusy && !d.gate.sleeps);
    d.gate.onSleep=[](OSObject *o){static_cast<NativeGopDisplay *>(o)->swapEdge_gated(nowAbs);};
    nowAbs=0;
    assert(d.swap_wait(nullptr,11,1,999)==kIOReturnTimeout && d.gate.sleeps==999);
    assert(d.timeline.completedSwapID==10);
    d.gate.sleeps=0;
    assert(d.swap_wait(nullptr,11,1,2)==kIOReturnTimeout && d.gate.sleeps==2);
    d.gate.sleeps=0;
    assert(!d.swap_wait(nullptr,0,8,0) && d.gate.sleeps==1);
    d.gate.sleeps=0;
    d.gate.onSleep=[](OSObject *o){
        auto &g=*static_cast<NativeGopDisplay *>(o);
        assert(!g.abort_swap_gated(g.fence,nullptr,8) && !g.fence);
    };
    assert(!d.swap_wait(nullptr,11,1,0) && d.gate.sleeps==1);
    d.gate.sleeps=0;
    d.timeline.noteSubmit(12);
    IOMFBSwapIORequest latched{12};
    d.current=&latched;
    d.gate.onSleep=[](OSObject *o){
        auto &g=*static_cast<NativeGopDisplay *>(o);
        g.lastCompleted=12;
        assert(!g.swap_complete_gated());
    };
    assert(!d.swap_wait(nullptr,12,1,0) && d.gate.sleeps==1);
    d.timeline.noteSubmit(13);
    d.timeline.submitting=1;
    d.gate.sleeps=0;
    d.gate.onSleep=nullptr;
    d.gate.interrupt=true;
    assert(d.swap_wait(nullptr,13,2,0)==kIOReturnAborted);
    d.gate.interrupt=false;
    d.gate.sleeps=0;
    d.gate.onSleep=[](OSObject *o){static_cast<NativeGopDisplay *>(o)->fModeClosing=true;};
    assert(d.swap_wait(nullptr,13,1,1)==kIOReturnOffline);
    {
        // A held swap the family dropped as obsolete (dropObsoleteSwaps_gated before holdDefers) was never shown: its wait is not
        // answered at the abort but when the swap that superseded it latches, within the budget (ANALYSIS-display-hold-fix-1214).
        NativeGopDisplay h;
        IOMFBSwapIORequest dropped{21}, newer{22};
        h.lastCompleted=20;
        h.timeline.noteSubmit(20);
        h.timeline.noteComplete(20);
        h.timeline.noteSubmit(21);
        h.timeline.noteSubmit(22);
        h.queue=&newer;   // 22 stays queued (held), 21 is aborted out of the queue
        assert(!h.abort_swap_gated(&dropped,nullptr,8) && h.gate.wakes==1);
        assert(h.timeline.completedSwapID==20 && h.timeline.isAborted(21));
        assert(h.swap_wait(nullptr,21,highBit|1u,0)==kIOReturnBusy && !h.gate.sleeps && !h.fWaitReleased);
        assert(h.swap_wait(nullptr,21,highBit|0u,0)==kIOReturnBusy);   // buffer-released polls too: not shown yet
        h.gate.onSleep=[](OSObject *o){
            auto &g=*static_cast<NativeGopDisplay *>(o);
            if(g.gate.sleeps<3)return;   // the hold ends, 22 is programmed, then latches at the third edge
            g.current=g.queue;
            g.queue=nullptr;
            g.lastCompleted=22;
            assert(!g.swap_complete_gated());
        };
        assert(!h.swap_wait(nullptr,21,1,0) && h.gate.sleeps==3);
        assert(h.timeline.droppedWaits.waits==3 && h.timeline.droppedWaits.latched==1 && h.fWaitReleased==1);   // two busy polls, one wait
        assert(!h.timeline.isAborted(21));

        // Dropped, then nothing left in flight (the queue went idle, e.g. swap_cancel_all at the connection's close): at once.
        IOMFBSwapIORequest tail{23};
        h.timeline.noteSubmit(23);
        h.gate.sleeps=0;
        h.gate.onSleep=nullptr;
        assert(!h.abort_swap_gated(&tail,nullptr,8));
        assert(!h.swap_wait(nullptr,23,1,0) && !h.gate.sleeps);
        assert(h.timeline.droppedWaits.idle==1 && h.timeline.completedSwapID==22);

        // Dropped while a later swap never latches (the display went dark, a GPU that never retires): the budget ends the wait.
        IOMFBSwapIORequest gone{24}, stuck{25};
        h.timeline.noteSubmit(24);
        h.timeline.noteSubmit(25);
        h.queue=&stuck;
        assert(!h.abort_swap_gated(&gone,nullptr,8));
        assert(h.swap_wait(nullptr,24,1,3)==kIOReturnTimeout && h.gate.sleeps==3);
        assert(h.timeline.droppedWaits.timedOut==1 && h.timeline.droppedWaits.waits==5);

        // ... and the connection closing ends it at once.
        h.gate.sleeps=0;
        h.gate.onSleep=[](OSObject *o){static_cast<NativeGopDisplay *>(o)->fModeClosing=true;};
        assert(h.swap_wait(nullptr,24,1,0)==kIOReturnOffline && h.gate.sleeps==1);
    }
    {
        // Head-inserted cursor-only swaps completing via swap_complete_gated write kLastCompletedSwap = cursorID
        // in IOMobileFramebufferLegacy, but must never complete an older queued base swap.
        NativeGopDisplay c;
        IOMFBSwapIORequest base31{31}, cursor32{32}, cursor33{33};
        c.lastCompleted = 30;
        c.timeline.noteSubmit(30);
        c.timeline.noteComplete(30);
        c.timeline.noteSubmit(31);
        c.timeline.noteSubmit(32);
        c.queue = &base31;
        c.current = &cursor32;
        c.timeline.markCursorSwap(32);
        c.timeline.completingCursor = true;
        // Simulate Apple's IOMobileFramebufferLegacy::swap_complete_gated advancing kLastCompletedSwap to 32.
        c.lastCompleted = 32;
        assert(!c.swap_complete_gated());
        c.current = nullptr;
        assert(c.timeline.completedSwapID == 30);
        assert(c.swap_wait(nullptr, 32, highBit | 1u, 0) == kIOReturnSuccess);
        assert(c.swap_wait(nullptr, 31, highBit | 0u, 0) == kIOReturnBusy);
        assert(c.swap_wait(nullptr, 31, highBit | 1u, 0) == kIOReturnBusy);

        // Blocking wait on base31 stays blocked across cursor33 completion, then completes when base31 latches.
        c.gate.sleeps = 0;
        c.gate.onSleep = [](OSObject *o) {
            auto &g = *static_cast<NativeGopDisplay *>(o);
            if (g.gate.sleeps == 1) {
                static IOMFBSwapIORequest c33{33};
                g.timeline.noteSubmit(33);
                g.timeline.markCursorSwap(33);
                g.current = &c33;
                g.lastCompleted = 33;
                assert(!g.swap_complete_gated());
                g.current = nullptr;
                return;
            }
            if (g.gate.sleeps == 2) {
                static IOMFBSwapIORequest b31{31};
                g.queue = nullptr;
                g.current = &b31;
                g.timeline.completingCursor = false;
                g.lastCompleted = 31;
                assert(!g.swap_complete_gated());
                g.current = nullptr;
            }
        };
        assert(!c.swap_wait(nullptr, 31, 1, 0) && c.gate.sleeps == 2);
        assert(c.timeline.completedSwapID == 31);

        // Cancelled base34 completes immediately even while cursor33 stays active as current.
        IOMFBSwapIORequest base34{34};
        c.timeline.noteSubmit(34);
        c.timeline.noteSubmit(35);
        c.timeline.markCursorSwap(35);
        c.current = &cursor33;
        assert(!c.abort_swap_gated(&base34, nullptr, 8));
        c.gate.sleeps = 0;
        c.gate.onSleep = nullptr;
        assert(!c.swap_wait(nullptr, 34, 1, 0) && !c.gate.sleeps);
    }
    std::puts("NativeGopDisplay swap_wait retirement cases passed");
    return 0;
}
