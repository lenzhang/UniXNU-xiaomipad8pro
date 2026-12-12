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
    std::puts("NativeGopDisplay swap_wait retirement cases passed");
    return 0;
}
