// SPDX-License-Identifier: GPL-2.0-or-later
int main()
{
    constexpr uint32_t highBit = 0x80000000u;
    const struct {
        uint32_t lastCompleted, swapID, options;
        bool directMayFetch;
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
        {10,  9, 0, true, kIOReturnBusy},           // the panel may still fetch directly
    };

    for (const auto &test : cases) {
        NativeGopDisplay display;
        IOMFBSwapIORequest queued{test.swapID};
        display.queue=&queued;
        display.timeline.noteSubmit(test.swapID);
        display.lastCompleted = test.lastCompleted;
        display.fDirectMayFetch = test.directMayFetch;
        const IOReturn result = display.swap_wait(nullptr, test.swapID, test.options, 0);
        if (result != test.expected) {
            std::fprintf(stderr, "swap_wait: last=%u swap=%u options=%#x direct=%d returned %d, expected %d\n",
                         test.lastCompleted, test.swapID, test.options, test.directMayFetch, result, test.expected);
            return 1;
        }
        assert(display.fWaitReleased == (test.expected == kIOReturnSuccess ? 1u : 0u));
    }
    NativeGopDisplay d;
    IOMFBSwapIORequest fence{11};
    d.lastCompleted=10;
    d.fence=&fence;
    d.timeline.noteSubmit(11);
    assert(d.swap_wait(nullptr,11,highBit|8,0)==kIOReturnBusy && !d.gate.sleeps);
    d.abortResult=kIOReturnBusy;
    assert(d.abort_swap_gated(&fence,nullptr,0)==kIOReturnBusy && !d.gate.wakes);
    d.gate.onSleep=[](OSObject *o){static_cast<NativeGopDisplay *>(o)->swapEdge_gated(nowAbs);};
    nowAbs=0;
    assert(d.swap_wait(nullptr,11,1,999)==kIOReturnTimeout && d.gate.sleeps==25);
    assert(d.timeline.completedSwapID==10);
    d.gate.sleeps=0;
    assert(d.swap_wait(nullptr,11,1,2)==kIOReturnTimeout && d.gate.sleeps==2);
    d.gate.sleeps=0;
    assert(!d.swap_wait(nullptr,0,8,0) && d.gate.sleeps==1);
    d.gate.sleeps=0;
    d.gate.onSleep=[](OSObject *o){
        auto &g=*static_cast<NativeGopDisplay *>(o);
        auto *s=g.fence;
        g.fence=nullptr;
        g.abortResult=0;
        assert(!g.abort_swap_gated(s,nullptr,0));
    };
    assert(!d.swap_wait(nullptr,11,1,0) && d.gate.sleeps==1);
    d.gate.sleeps=0;
    d.timeline.noteSubmit(12);
    d.current=&fence;
    d.gate.onSleep=[](OSObject *o){
        auto &g=*static_cast<NativeGopDisplay *>(o);
        g.current=nullptr;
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
    std::puts("NativeGopDisplay swap_wait retirement cases passed");
    return 0;
}
